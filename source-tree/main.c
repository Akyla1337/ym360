// ym360: a Yandex Music client for the Xbox 360. xsdk drives the GPU and audio; the unofficial yandex-music API
// (MarshalX) provides OAuth Device Flow, search, charts, My Wave, favorites, and signed MP3 streams.

#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "player.h"
#include "stb_image.h"
#include "ui.h"
#include "ym_api.h"
#include "ym_http.h"
#include "xsdk/gpu.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"
#include "xsdk/present.h"
#include "xsdk/splash.h"
#include "xsdk/thread.h"
#include "xsdk/xam.h"

enum {
	SPLASH_MS = 2000,
	BUFFERS = 3,
	SWAP_INTERVAL = 1,
	BEGIN_TIMEOUT_MS = 5000,
	SHELL_PAD = 12,
	SIDEBAR_W = 228,
	BAR_H = 78,
	BAR_GAP = 10,
	ROW_H = 52,
	COVER_N = 96,
};

/* ---------------------------------------------------------------- worker */

typedef enum {
	JOB_NONE = 0,
	JOB_PING,
	JOB_AUTH_CODE,
	JOB_AUTH_POLL,
	JOB_SEARCH,
	JOB_SEARCH_ARTISTS,
	JOB_ARTIST,
	JOB_ALBUM,
	JOB_PLAYLISTS,
	JOB_PLAYLISTS_BG,
	JOB_PLAYLIST,
	JOB_CHARTS,
	JOB_WAVE,
	JOB_WAVE_NEXT,
	JOB_WAVE_PREFETCH,
	JOB_LIKES,
	JOB_LIKES_BG,
	JOB_DISLIKES_BG,
	JOB_FAVORITE,
	JOB_DISLIKE,
	JOB_LIKES_ARTISTS_BG,
	JOB_FAVORITE_ARTIST,
	JOB_FAVORITE_PLAYLIST,
	JOB_FEEDBACK,
	JOB_TRACK,
	JOB_COVER,
	JOB_LYRICS,
	JOB_LYRICS_SEARCH,
	JOB_LYRICS_PICK,
} JobKind;

typedef enum {
	W_IDLE = 0,
	W_RUNNING,
	W_DONE,
	W_ERROR,
} JobState;

typedef struct {
	pthread_mutex_t m;
	pthread_cond_t cv;
	pthread_t thread;
	int running;
	JobKind kind; // queued job for worker_main; JOB_NONE once picked up
	JobKind active_kind; // job currently running or awaiting worker_take
	JobState state;
	JobKind done_kind; // which job the last DONE/ERROR belongs to
	int aborted; // 1 when a background transfer was cancelled to serve a foreground action

	// requests
	char token[512];
	char query[256];
	char device_code[160];
	char cover_url[400];
	int wave_fresh;
	YmWaveCtx wave_ctx;
	char wave_recent[48][48];
	int wave_recent_count;
	char target_id[32]; // artist or album id
	YmPlaylistCategory pl_cat;
	char pl_uid[32];
	char pl_kind[24];
	char pl_uuid[64];
	YmPlaylist pl_req;
	YmTrack track;
	YmArtist artist_req;
	int liked;
	int disliked;
	uint32_t job_seq; // caller-assigned token to discard stale JOB_TRACK completions
	int lyrics_pick_id;

	// results
	YmDeviceCode devcode;
	YmTrackList list;
	YmArtistList artists;
	YmArtistBrief artist_brief;
	YmAlbum album_meta;
	YmPlaylistList playlists;
	YmPlaylist playlist_meta;
	YmLikedIds liked_ids;
	YmLikedIds disliked_ids;
	YmLikedIds liked_artist_ids;
	int likes_total;
	int liked_artists_total;
	YmLyrics lyrics;
	YmLyricSearch lyrics_search;
	int lyrics_rc;
	uint8_t *payload; // mp3 bytes; ownership passes to main
	size_t payload_size;
	YmStream *stream; // owned ref for progressive JOB_TRACK; ownership passes to main
	uint32_t *cover_argb; // pre-decoded ARGB cover pixels from JOB_COVER; ownership passes to main
	int cover_w;
	int cover_h;
	uint32_t cover_acc_top;
	uint32_t cover_acc_bot;
	int preview;
	int auth_pending;
	char token_out[512];
	int http_code;
	YmProgress progress;
	char error[256];
} Worker;

static Worker W;

// Non-blocking FIFO telemetry queue drained sequentially on the single worker thread (keeps mbedTLS & uid cache
// strictly single-threaded while preserving skip/finish/dislike/play-audio events across fast user navigation).
enum { FB_MAX = 48 };

typedef struct {
	uint32_t seq;
	int is_play_audio;
	YmWaveFbType wtype;
	char session_id[128];
	char batch_id[96];
	char track_id[24];
	char album_id[24];
	char play_id[48];
	char from[64];
	char ts[32];
	int duration_s;
	double played_s;
	double end_pos_s;
	uint8_t retries;
} FbEvent;

static struct {
	pthread_mutex_t m;
	int ready;
	FbEvent items[FB_MAX];
	int count;
	uint32_t next_seq;
} FB;

static void fb_init(void)
{
	if (!FB.ready) {
		pthread_mutex_init(&FB.m, NULL);
		FB.ready = 1;
	}
	pthread_mutex_lock(&FB.m);
	FB.count = 0;
	FB.next_seq = 1u;
	pthread_mutex_unlock(&FB.m);
}

static void fb_shutdown(void)
{
	if (FB.ready) {
		pthread_mutex_destroy(&FB.m);
		FB.ready = 0;
	}
}

static int fb_count(void)
{
	if (!FB.ready)
		return 0;
	pthread_mutex_lock(&FB.m);
	const int c = FB.count;
	pthread_mutex_unlock(&FB.m);
	return c;
}

static void fb_push_event(const FbEvent *ev_in)
{
	if (!FB.ready || !ev_in)
		return;
	pthread_mutex_lock(&FB.m);
	if (FB.count >= FB_MAX) {
		memmove(&FB.items[0], &FB.items[1], (size_t)(FB_MAX - 1) * sizeof FB.items[0]);
		FB.count = FB_MAX - 1;
	}
	FbEvent *const dst = &FB.items[FB.count++];
	*dst = *ev_in;
	dst->seq = FB.next_seq++;
	dst->retries = 0;
	pthread_mutex_unlock(&FB.m);
}

static void fb_push_wave(const char *session_id, const char *batch_id, YmWaveFbType type, const char *track_id,
	const char *album_id, double played_s)
{
	FbEvent ev;
	memset(&ev, 0, sizeof ev);
	ev.is_play_audio = 0;
	ev.wtype = type;
	if (session_id && session_id[0])
		snprintf(ev.session_id, sizeof ev.session_id, "%s", session_id);
	if (batch_id && batch_id[0])
		snprintf(ev.batch_id, sizeof ev.batch_id, "%s", batch_id);
	if (track_id && track_id[0])
		snprintf(ev.track_id, sizeof ev.track_id, "%s", track_id);
	if (album_id && album_id[0])
		snprintf(ev.album_id, sizeof ev.album_id, "%s", album_id);
	ev.played_s = played_s > 0.0 ? played_s : 0.0;
	ym_http_utc_iso(ev.ts, sizeof ev.ts);
	fb_push_event(&ev);
}

static void fb_push_play_audio(const YmTrack *track, const char *play_id, const char *from_label, int duration_s,
	double played_s, double end_pos_s)
{
	if (!track || !track->id[0])
		return;
	FbEvent ev;
	memset(&ev, 0, sizeof ev);
	ev.is_play_audio = 1;
	snprintf(ev.track_id, sizeof ev.track_id, "%s", track->id);
	if (track->album_id[0])
		snprintf(ev.album_id, sizeof ev.album_id, "%s", track->album_id);
	if (play_id && play_id[0])
		snprintf(ev.play_id, sizeof ev.play_id, "%s", play_id);
	snprintf(ev.from, sizeof ev.from, "%s", (from_label && from_label[0]) ? from_label : "ym360");
	ev.duration_s = duration_s;
	ev.played_s = played_s;
	ev.end_pos_s = end_pos_s;
	ym_http_utc_iso(ev.ts, sizeof ev.ts);
	fb_push_event(&ev);
}

// Worker thread only.
static void fb_drain(const char *token, YmProgress *progress, int max_items, int wave_only)
{
	if (!FB.ready || !token || !token[0])
		return;
	for (int done = 0; done < max_items; done++) {
		if (progress && progress->cancel)
			break;
		FbEvent ev;
		int found = 0;
		pthread_mutex_lock(&FB.m);
		for (int i = 0; i < FB.count; i++) {
			if (!wave_only || !FB.items[i].is_play_audio) {
				ev = FB.items[i];
				found = 1;
				break;
			}
		}
		pthread_mutex_unlock(&FB.m);
		if (!found)
			break;

		if (ev.is_play_audio)
			(void)ym_play_audio(token, ev.track_id, ev.album_id, ev.play_id, ev.from, ev.duration_s, ev.played_s,
				ev.end_pos_s, ev.ts, progress);
		else
			(void)ym_wave_feedback(token, ev.session_id, ev.batch_id, ev.wtype, ev.track_id, ev.album_id,
				ev.played_s, ev.ts, progress);

		const int cancelled = (progress && progress->cancel) ? 1 : 0;
		pthread_mutex_lock(&FB.m);
		int idx = -1;
		for (int i = 0; i < FB.count; i++) {
			if (FB.items[i].seq == ev.seq) {
				idx = i;
				break;
			}
		}
		if (idx >= 0) {
			if (cancelled && FB.items[idx].retries < 2u) {
				FB.items[idx].retries++;
			} else {
				if (idx + 1 < FB.count)
					memmove(&FB.items[idx], &FB.items[idx + 1],
						(size_t)(FB.count - idx - 1) * sizeof FB.items[0]);
				FB.count--;
			}
		}
		pthread_mutex_unlock(&FB.m);
		if (cancelled)
			break;
	}
}

static void compute_cover_accent(const unsigned char *px, int w, int h, uint32_t *out_top, uint32_t *out_bot);

// Validate MPEG Layer III data rather than trusting a codec label; Yandex may return a playlist/container.
static int mp3_header_at(const uint8_t *data, size_t size, size_t at, size_t *frame_len)
{
	if (at + 4 > size || data[at] != 0xFF || (data[at + 1] & 0xE0) != 0xE0)
		return 0;
	const unsigned version = (data[at + 1] >> 3) & 3u;
	const unsigned layer = (data[at + 1] >> 1) & 3u;
	const unsigned bitrate_index = (data[at + 2] >> 4) & 15u;
	const unsigned rate_index = (data[at + 2] >> 2) & 3u;
	if (version == 1u || layer != 1u || bitrate_index == 0u || bitrate_index == 15u || rate_index == 3u)
		return 0;
	static const int mpeg1_l3_kbps[16] = { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0 };
	static const int mpeg2_l3_kbps[16] = { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 };
	static const int base_rate[3] = { 44100, 48000, 32000 };
	int rate = base_rate[rate_index];
	if (version == 2u)
		rate /= 2;
	else if (version == 0u)
		rate /= 4;
	const int kbps = version == 3u ? mpeg1_l3_kbps[bitrate_index] : mpeg2_l3_kbps[bitrate_index];
	const size_t length = (size_t)((version == 3u ? 144 : 72) * kbps * 1000 / rate) + ((data[at + 2] >> 1) & 1u);
	if (length < 24u || at + length + 4u > size)
		return 0;
	if (frame_len)
		*frame_len = length;
	return 1;
}

enum { STREAM_START_BYTES = 192 * 1024 };

// Returns the byte length of a leading ID3v2 tag (including header and optional 10-byte footer), or 0.
static size_t id3v2_tag_size(const uint8_t *data, size_t size)
{
	if (!data || size < 10 || memcmp(data, "ID3", 3) != 0)
		return 0;
	if ((data[6] & 0x80u) || (data[7] & 0x80u) || (data[8] & 0x80u) || (data[9] & 0x80u))
		return 0;
	const size_t body = ((size_t)data[6] << 21) | ((size_t)data[7] << 14) | ((size_t)data[8] << 7) | (size_t)data[9];
	if (body > 16u * 1024u * 1024u)
		return 0;
	const size_t footer = (data[5] & 0x10u) ? 10u : 0u;
	return 10u + body + footer;
}

static int payload_is_mp3(const uint8_t *data, size_t size)
{
	const size_t start = id3v2_tag_size(data, size);
	if (start >= size)
		return 0;
	const size_t limit = size - start < 1024u * 1024u ? size : start + 1024u * 1024u;
	for (size_t i = start; i + 4 < limit; i++) {
		size_t frame_len = 0;
		if (mp3_header_at(data, size, i, &frame_len) && mp3_header_at(data, size, i + frame_len, NULL))
			return 1;
	}
	return 0;
}

static void worker_lock(void)
{
	pthread_mutex_lock(&W.m);
}

static void worker_unlock(void)
{
	pthread_mutex_unlock(&W.m);
}

static int job_is_lyrics(JobKind kind)
{
	return kind == JOB_LYRICS || kind == JOB_LYRICS_SEARCH || kind == JOB_LYRICS_PICK;
}

static int job_is_background(JobKind kind)
{
	return kind == JOB_COVER || kind == JOB_PLAYLISTS_BG || kind == JOB_LIKES_BG || kind == JOB_DISLIKES_BG ||
		kind == JOB_LIKES_ARTISTS_BG || kind == JOB_WAVE_PREFETCH || kind == JOB_FEEDBACK || job_is_lyrics(kind);
}

static void worker_submit_locked(JobKind kind)
{
	W.kind = kind;
	W.active_kind = kind;
	W.state = W_RUNNING;
	W.aborted = 0;
	W.error[0] = '\0';
	W.http_code = 0;
	W.auth_pending = 0;
	W.progress.done = 0;
	W.progress.total = 0;
	W.progress.cancel = 0;
	W.progress.attempt = 0;
	W.progress.max_attempts = 0;
	pthread_cond_broadcast(&W.cv);
}

static int worker_busy(void)
{
	worker_lock();
	const int busy = W.state != W_IDLE;
	worker_unlock();
	return busy;
}

static JobKind worker_active_kind(void)
{
	worker_lock();
	const JobKind k = W.state == W_RUNNING ? W.active_kind : JOB_NONE;
	worker_unlock();
	return k;
}

static void worker_cancel_background(void)
{
	worker_lock();
	if (W.state == W_RUNNING && job_is_background(W.active_kind))
		W.progress.cancel = 1;
	worker_unlock();
}

static void worker_cancel_track(void)
{
	worker_lock();
	if (W.state == W_RUNNING && W.active_kind == JOB_TRACK)
		W.progress.cancel = 1;
	worker_unlock();
}

static uint32_t worker_active_seq(void)
{
	worker_lock();
	const uint32_t s = W.state == W_RUNNING ? W.job_seq : 0u;
	worker_unlock();
	return s;
}

static void *worker_main(void *arg)
{
	(void)arg;
	// Core 0, HW thread 1: keep TLS/curl off the decode (2) and audio feeder (5) cores.
	(void)xsdk_thread_move(1);
	for (;;) {
		worker_lock();
		while (W.kind == JOB_NONE && W.running) {
			if (ym_http_stream_active()) {
				worker_unlock();
				(void)ym_http_stream_step(20);
				worker_lock();
				continue;
			}
			pthread_cond_wait(&W.cv, &W.m);
		}
		if (!W.running) {
			worker_unlock();
			ym_http_stream_stop_worker();
			break;
		}
		const JobKind kind = W.kind;
		W.kind = JOB_NONE;
		W.state = W_RUNNING;
		worker_unlock();

		char err[256] = { 0 };
		int rc = -1;
		int aborted = 0;
		switch (kind) {
		case JOB_PING: {
			YmBuffer body = { 0 };
			rc = ym_http_get("https://api.music.yandex.net/", NULL, &body);
			W.http_code = body.http_code;
			if (rc != 0) {
				snprintf(err, sizeof err, "сеть: %s", body.error[0] ? body.error : "недоступен");
				rc = -1;
			} else {
				rc = 0; // any HTTP answer means DNS, TLS and HTTP all worked
			}
			ym_buffer_free(&body);
			break;
		}
		case JOB_AUTH_CODE:
			rc = ym_auth_request_code(&W.devcode, err, sizeof err);
			break;
		case JOB_AUTH_POLL: {
			char tok[512] = { 0 };
			rc = ym_auth_poll(W.device_code, tok, sizeof tok, err, sizeof err);
			if (rc == 1) {
				snprintf(W.token_out, sizeof W.token_out, "%s", tok);
				W.auth_pending = 0;
				rc = 0;
			} else if (rc == 0) {
				W.auth_pending = 1;
				rc = 0;
			}
			break;
		}
		case JOB_SEARCH:
			rc = ym_search_tracks(W.token, W.query, &W.list, err, sizeof err);
			break;
		case JOB_SEARCH_ARTISTS:
			rc = ym_search_artists(W.token, W.query, &W.artists, err, sizeof err);
			break;
		case JOB_ARTIST:
			rc = ym_artist_brief(W.token, W.target_id, &W.artist_brief, err, sizeof err);
			break;
		case JOB_ALBUM:
			rc = ym_album_with_tracks(W.token, W.target_id, &W.album_meta, &W.list, err, sizeof err);
			break;
		case JOB_PLAYLISTS:
		case JOB_PLAYLISTS_BG:
			rc = ym_playlists_catalog(W.token, W.pl_cat, &W.playlists, &W.progress, err, sizeof err);
			if (W.progress.cancel) {
				aborted = 1;
				rc = -1;
			}
			break;
		case JOB_PLAYLIST:
			W.playlist_meta = W.pl_req;
			rc = ym_playlist_tracks(W.token, W.pl_uid, W.pl_kind, W.pl_uuid, &W.playlist_meta, &W.list, &W.progress,
				err, sizeof err);
			if (W.progress.cancel) {
				aborted = 1;
				rc = -1;
			}
			break;
		case JOB_CHARTS:
			rc = ym_charts(W.token, &W.list, err, sizeof err);
			break;
		case JOB_WAVE:
		case JOB_WAVE_NEXT:
		case JOB_WAVE_PREFETCH:
			fb_drain(W.token, &W.progress, 12, 1);
			if (W.progress.cancel) {
				aborted = 1;
				rc = -1;
			} else {
				rc = ym_wave_fetch(W.token, W.wave_fresh, &W.wave_ctx, W.wave_recent, W.wave_recent_count, &W.list,
					&W.progress, err, sizeof err);
				if (W.progress.cancel) {
					aborted = 1;
					rc = -1;
				}
			}
			break;
		case JOB_LIKES:
		case JOB_LIKES_BG:
			rc = ym_likes_tracks(W.token, &W.list, &W.liked_ids, &W.likes_total, err, sizeof err);
			break;
		case JOB_DISLIKES_BG:
			rc = ym_dislikes_tracks_ids(W.token, &W.disliked_ids, err, sizeof err);
			break;
		case JOB_FAVORITE:
			rc = ym_track_set_liked(W.token, W.track.id, W.track.album_id, W.liked, err, sizeof err);
			break;
		case JOB_DISLIKE:
			rc = ym_track_set_disliked(W.token, W.track.id, W.track.album_id, W.disliked, err, sizeof err);
			break;
		case JOB_LIKES_ARTISTS_BG:
			rc = ym_likes_artists(W.token, &W.artists, &W.liked_artist_ids, &W.liked_artists_total, err, sizeof err);
			break;
		case JOB_FAVORITE_ARTIST:
			rc = ym_artist_set_liked(W.token, W.artist_req.id, W.liked, err, sizeof err);
			break;
		case JOB_FAVORITE_PLAYLIST:
			rc = ym_playlist_set_liked(W.token, W.pl_req.uid, W.pl_req.kind, W.liked, err, sizeof err);
			break;
		case JOB_FEEDBACK:
			fb_drain(W.token, &W.progress, 6, 0);
			aborted = W.progress.cancel ? 1 : 0;
			rc = 0;
			break;
		case JOB_TRACK: {
			ym_http_stream_stop_worker();
			char url[1024] = { 0 };
			rc = ym_track_mp3_url(
				W.token, W.track.id, W.track.album_id, url, sizeof url, &W.preview, err, sizeof err);
			if (W.progress.cancel) {
				aborted = 1;
				rc = -1;
			} else if (rc == 0) {
				YmStream *const s = ym_stream_create(W.job_seq);
				if (!s || ym_http_stream_start(url, s) != 0) {
					if (s)
						ym_stream_release(s);
					snprintf(err, sizeof err, "не удалось открыть аудиопоток");
					rc = -1;
				} else {
					for (;;) {
						if (W.progress.cancel) {
							ym_http_stream_stop_worker();
							aborted = 1;
							rc = -1;
							break;
						}
						pthread_mutex_lock(&s->m);
						const size_t len = s->len;
						const size_t total = s->total;
						const int eof = s->eof;
						const int serr = s->error;
						const int sabort = s->aborted;
						const size_t id3 = id3v2_tag_size(s->buf, len);
						size_t need = id3 + (size_t)STREAM_START_BYTES;
						if (total > 0 && total < need)
							need = total;
						const int is_hls = len >= 7 && memcmp(s->buf, "#EXTM3U", 7) == 0;
						const int have_mp3 = (len >= need || eof) && !is_hls && payload_is_mp3(s->buf, len);
						char smsg[192] = { 0 };
						if (serr)
							snprintf(smsg, sizeof smsg, "%s", s->error_msg);
						pthread_mutex_unlock(&s->m);

						W.progress.done = (uint64_t)(len < need ? len : need);
						W.progress.total = (uint64_t)need;

						if (sabort || W.progress.cancel) {
							ym_http_stream_stop_worker();
							aborted = 1;
							rc = -1;
							break;
						}
						if (is_hls) {
							ym_http_stream_stop_worker();
							xsdk_log_write("ym360: server returned an HLS playlist, not an MP3 bitstream");
							snprintf(err, sizeof err, "сервер прислал HLS, MP3-декодер его не поддерживает");
							rc = -1;
							break;
						}
						if (serr) {
							ym_http_stream_stop_worker();
							snprintf(err, sizeof err, "скачивание: %s",
								smsg[0] ? smsg : "пустой/неверный ответ");
							rc = -1;
							break;
						}
						if (have_mp3) {
							if (eof) {
								// Short track/preview finished completely during prebuffer: hand off exact buffer.
								pthread_mutex_lock(&s->m);
								uint8_t *const buf = s->buf;
								const size_t sz = s->len;
								const int hcode = s->http_code;
								char ct[96];
								snprintf(ct, sizeof ct, "%s", s->content_type);
								s->buf = NULL;
								s->len = 0;
								s->cap = 0;
								pthread_mutex_unlock(&s->m);
								xsdk_log_write("ym360: audio HTTP %d type='%s' size=%u (complete)", hcode, ct,
									(unsigned)sz);
								W.payload = buf;
								W.payload_size = sz;
								W.stream = NULL;
								ym_stream_release(s);
							} else {
								xsdk_log_write("ym360: stream ready id=%s buffered=%u total=%u", W.track.id,
									(unsigned)len, (unsigned)total);
								W.payload = NULL;
								W.payload_size = 0;
								W.stream = s; // ownership of caller's ref passes to main
							}
							rc = 0;
							break;
						}
						if (eof) {
							ym_http_stream_stop_worker();
							xsdk_log_write("ym360: audio payload has no valid consecutive MP3 frames");
							snprintf(err, sizeof err, "ответ сервера не является поддерживаемым MP3");
							rc = -1;
							break;
						}
						if (!ym_http_stream_step(15))
							continue; // loop once more to observe eof/error set by stream completion
					}
					if (rc != 0)
						ym_stream_release(s);
				}
			}
			break;
		}
		case JOB_COVER: {
			YmBuffer body = { 0 };
			const int download_rc = ym_http_download_timeout(W.cover_url, NULL, &body, &W.progress, 12);
			if (W.progress.cancel) {
				ym_buffer_free(&body);
				aborted = 1;
				rc = -1;
			} else if (download_rc != 0 || body.http_code != 200 || !body.data || body.len == 0) {
				xsdk_log_write("ym360: cover fail HTTP %d bytes=%u type='%s' err='%s'", body.http_code,
					(unsigned)body.len, body.content_type, body.error);
				snprintf(err, sizeof err, "обложка: %s", body.error[0] ? body.error : "пустой/неверный ответ");
				ym_buffer_free(&body);
				rc = -1;
			} else {
				// Decode JPEG, extract accent, and swizzle to ARGB on the worker thread so the UI never hitches.
				int cw = 0;
				int ch = 0;
				int ccomp = 0;
				unsigned char *const px = stbi_load_from_memory(body.data, (int)body.len, &cw, &ch, &ccomp, 4);
				ym_buffer_free(&body);
				if (W.progress.cancel) {
					stbi_image_free(px);
					aborted = 1;
					rc = -1;
				} else if (!px || cw <= 0 || ch <= 0 || cw > 512 || ch > 512) {
					xsdk_log_write("ym360: cover decode fail (%dx%d): %s", cw, ch, stbi_failure_reason());
					stbi_image_free(px);
					snprintf(err, sizeof err, "обложка: ошибка декодирования");
					rc = -1;
				} else {
					uint32_t *const words = malloc((size_t)cw * (size_t)ch * sizeof(uint32_t));
					if (!words) {
						stbi_image_free(px);
						snprintf(err, sizeof err, "обложка: нет памяти");
						rc = -1;
					} else {
						uint32_t acc_top = 0;
						uint32_t acc_bot = 0;
						compute_cover_accent(px, cw, ch, &acc_top, &acc_bot);
						const int n = cw * ch;
						for (int i = 0; i < n; i++) {
							const unsigned char r = px[i * 4];
							const unsigned char g = px[i * 4 + 1];
							const unsigned char b = px[i * 4 + 2];
							const unsigned char a = px[i * 4 + 3];
							words[i] = ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
						}
						stbi_image_free(px);
						W.cover_argb = words;
						W.cover_w = cw;
						W.cover_h = ch;
						W.cover_acc_top = acc_top;
						W.cover_acc_bot = acc_bot;
						rc = 0;
					}
				}
			}
			break;
		}
		case JOB_LYRICS: {
			const int lrc = ym_track_lyrics(W.token, &W.track, &W.lyrics, &W.progress, err, sizeof err);
			if (W.progress.cancel) {
				aborted = 1;
				rc = -1;
			} else if (lrc >= 0) {
				W.lyrics_rc = lrc;
				rc = 0;
			} else {
				rc = -1;
			}
			break;
		}
		case JOB_LYRICS_SEARCH: {
			const int cnt = ym_lyrics_search(W.query, &W.lyrics_search, &W.progress, err, sizeof err);
			if (W.progress.cancel) {
				aborted = 1;
				rc = -1;
			} else if (cnt >= 0) {
				W.lyrics_rc = cnt;
				rc = 0;
			} else {
				rc = -1;
			}
			break;
		}
		case JOB_LYRICS_PICK: {
			const int lrc = ym_lyrics_get_by_id(W.lyrics_pick_id, &W.lyrics, &W.progress, err, sizeof err);
			if (W.progress.cancel) {
				aborted = 1;
				rc = -1;
			} else if (lrc >= 0) {
				W.lyrics_rc = lrc;
				rc = 0;
			} else {
				rc = -1;
			}
			break;
		}
		default:
			break;
		}

		worker_lock();
		W.done_kind = kind;
		W.aborted = aborted;
		if (rc == 0) {
			W.state = W_DONE;
			W.error[0] = '\0';
		} else {
			W.state = W_ERROR;
			snprintf(W.error, sizeof W.error, "%s", err[0] ? err : "неизвестная ошибка");
		}
		pthread_cond_broadcast(&W.cv);
		worker_unlock();
	}
	return NULL;
}

static JobKind worker_take(JobState *state, int *aborted_out)
{
	worker_lock();
	JobKind kind = JOB_NONE;
	if (W.state == W_DONE || W.state == W_ERROR) {
		kind = W.done_kind;
		*state = W.state;
		if (aborted_out)
			*aborted_out = W.aborted;
		W.state = W_IDLE;
		W.active_kind = JOB_NONE;
		W.aborted = 0;
	}
	worker_unlock();
	return kind;
}

/* ------------------------------------------------ on-screen keyboard */
// Built-in UTF-8 QWERTY / ЙЦУКЕН / symbols keyboard. Replaces XamShowKeyboardUI, whose async call previously read
// stack-local UTF-16 buffers (causing garbled glyphs) and on Xbox 360 is locked to an alphabetical layout.

enum {
	KB_ROWS = 5,
	KB_MAX_COLS = 12,
	KB_MAX_BYTES = 240,
};

typedef enum {
	KB_EN = 0,
	KB_RU = 1,
	KB_SYM = 2,
} KbLayout;

typedef enum {
	KACT_CHAR = 0,
	KACT_SHIFT,
	KACT_LANG,
	KACT_SYM,
	KACT_SPACE,
	KACT_BKSP,
	KACT_CLEAR,
	KACT_SUBMIT,
} KbAction;

typedef struct {
	const char *label;
	KbAction act;
	float x;
	float w;
} KbCell;

static struct {
	int open;
	int result; // 0 active/none, 1 submitted, -1 cancelled
	KbLayout layout;
	KbLayout alpha_layout; // remembers RU vs EN across openings and symbol toggles
	int shift;
	int row;
	int col;
	char buf[256];
	size_t len; // byte length in buf (always on a UTF-8 codepoint boundary)
	int repeat_dir; // bitmask of held directional input
	double next_dir_at;
	double next_bksp_at;
	double caret_reset_at;
	int prev_lt;
	int prev_rt;
	int wait_release_a; // ignore A/X still held from the frame that opened the keyboard
	int wait_release_x;
	char title[96];
} KB = { .alpha_layout = KB_RU };

static const char *const kb_digits[10] = { "1", "2", "3", "4", "5", "6", "7", "8", "9", "0" };

static const char *const kb_en_r1_lo[10] = { "q", "w", "e", "r", "t", "y", "u", "i", "o", "p" };
static const char *const kb_en_r1_hi[10] = { "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P" };
static const char *const kb_en_r2_lo[9] = { "a", "s", "d", "f", "g", "h", "j", "k", "l" };
static const char *const kb_en_r2_hi[9] = { "A", "S", "D", "F", "G", "H", "J", "K", "L" };
static const char *const kb_en_r3_lo[9] = { "z", "x", "c", "v", "b", "n", "m", "-", "'" };
static const char *const kb_en_r3_hi[9] = { "Z", "X", "C", "V", "B", "N", "M", "-", "'" };

static const char *const kb_ru_r1_lo[12] = { "й", "ц", "у", "к", "е", "н", "г", "ш", "щ", "з", "х", "ъ" };
static const char *const kb_ru_r1_hi[12] = { "Й", "Ц", "У", "К", "Е", "Н", "Г", "Ш", "Щ", "З", "Х", "Ъ" };
static const char *const kb_ru_r2_lo[11] = { "ф", "ы", "в", "а", "п", "р", "о", "л", "д", "ж", "э" };
static const char *const kb_ru_r2_hi[11] = { "Ф", "Ы", "В", "А", "П", "Р", "О", "Л", "Д", "Ж", "Э" };
static const char *const kb_ru_r3_lo[10] = { "я", "ч", "с", "м", "и", "т", "ь", "б", "ю", "ё" };
static const char *const kb_ru_r3_hi[10] = { "Я", "Ч", "С", "М", "И", "Т", "Ь", "Б", "Ю", "Ё" };

static const char *const kb_sym_r1[10] = { "-", "/", ":", ";", "(", ")", "&", "@", "\"", "'" };
static const char *const kb_sym_r2[10] = { ".", ",", "?", "!", "+", "=", "_", "#", "%", "№" };
static const char *const kb_sym_r3[9] = { "[", "]", "{", "}", "*", "~", "^", "<", ">" };

static int kb_is_open(void)
{
	return KB.open;
}

// Single source of truth for key labels and horizontal pixel positions (shared by navigation and drawing).
static int kb_build_row(KbLayout layout, int shift, int row, float grid_x, float grid_w, KbCell out[KB_MAX_COLS])
{
	const float gap = 7.0f;
	const float unit = 71.5f; // 12 * 71.5 + 11 * 7 = 935 px
	int n = 0;
	float weights[KB_MAX_COLS];

	if (row == 0) {
		for (int i = 0; i < 10; i++) {
			out[n++] = (KbCell){ kb_digits[i], KACT_CHAR, 0.0f, 0.0f };
			weights[n - 1] = 1.0f;
		}
		out[n++] = (KbCell){ "←", KACT_BKSP, 0.0f, 0.0f };
		weights[n - 1] = 1.5f;
	} else if (row == 1) {
		const char *const *src = layout == KB_RU ? (shift ? kb_ru_r1_hi : kb_ru_r1_lo)
												 : (layout == KB_EN ? (shift ? kb_en_r1_hi : kb_en_r1_lo) : kb_sym_r1);
		const int cnt = layout == KB_RU ? 12 : 10;
		for (int i = 0; i < cnt; i++) {
			out[n++] = (KbCell){ src[i], KACT_CHAR, 0.0f, 0.0f };
			weights[n - 1] = 1.0f;
		}
	} else if (row == 2) {
		const char *const *src = layout == KB_RU ? (shift ? kb_ru_r2_hi : kb_ru_r2_lo)
												 : (layout == KB_EN ? (shift ? kb_en_r2_hi : kb_en_r2_lo) : kb_sym_r2);
		const int cnt = layout == KB_RU ? 11 : (layout == KB_EN ? 9 : 10);
		for (int i = 0; i < cnt; i++) {
			out[n++] = (KbCell){ src[i], KACT_CHAR, 0.0f, 0.0f };
			weights[n - 1] = 1.0f;
		}
	} else if (row == 3) {
		if (layout == KB_SYM) {
			for (int i = 0; i < 9; i++) {
				out[n++] = (KbCell){ kb_sym_r3[i], KACT_CHAR, 0.0f, 0.0f };
				weights[n - 1] = 1.0f;
			}
		} else {
			out[n++] = (KbCell){ "↑ Aa", KACT_SHIFT, 0.0f, 0.0f };
			weights[n - 1] = 1.45f;
			const char *const *src = layout == KB_RU ? (shift ? kb_ru_r3_hi : kb_ru_r3_lo)
													 : (shift ? kb_en_r3_hi : kb_en_r3_lo);
			const int cnt = layout == KB_RU ? 10 : 9;
			for (int i = 0; i < cnt; i++) {
				out[n++] = (KbCell){ src[i], KACT_CHAR, 0.0f, 0.0f };
				weights[n - 1] = 1.0f;
			}
		}
	} else {
		const char *const lang_lbl = "RU / EN";
		const char *const sym_lbl = layout == KB_SYM ? (KB.alpha_layout == KB_RU ? "АБВ" : "ABC") : "!@#";
		out[0] = (KbCell){ lang_lbl, KACT_LANG, 0.0f, 0.0f };
		weights[0] = 1.65f;
		out[1] = (KbCell){ sym_lbl, KACT_SYM, 0.0f, 0.0f };
		weights[1] = 1.40f;
		out[2] = (KbCell){ "Пробел", KACT_SPACE, 0.0f, 0.0f };
		weights[2] = 5.10f;
		out[3] = (KbCell){ "Очистить", KACT_CLEAR, 0.0f, 0.0f };
		weights[3] = 1.75f;
		out[4] = (KbCell){ "Искать", KACT_SUBMIT, 0.0f, 0.0f };
		weights[4] = 2.35f;
		n = 5;
		float sum = 0.0f;
		for (int i = 0; i < n; i++)
			sum += weights[i];
		const float avail = grid_w - gap * (float)(n - 1);
		float x = grid_x;
		for (int i = 0; i < n; i++) {
			out[i].x = x;
			out[i].w = avail * (weights[i] / sum);
			x += out[i].w + gap;
		}
		return n;
	}

	float total = gap * (float)(n - 1);
	for (int i = 0; i < n; i++)
		total += weights[i] * unit;
	float x = grid_x + (grid_w - total) * 0.5f;
	for (int i = 0; i < n; i++) {
		out[i].x = x;
		out[i].w = weights[i] * unit;
		x += out[i].w + gap;
	}
	return n;
}

static void kb_clamp_col(void)
{
	KbCell cells[KB_MAX_COLS];
	const int n = kb_build_row(KB.layout, KB.shift, KB.row, 0.0f, 936.0f, cells);
	if (KB.col < 0)
		KB.col = 0;
	if (KB.col >= n)
		KB.col = n - 1;
}

static void kb_append_utf8(const char *s, double now)
{
	if (!s || !s[0])
		return;
	const size_t add = strlen(s);
	if (KB.len + add > KB_MAX_BYTES || KB.len + add >= sizeof KB.buf)
		return;
	memcpy(KB.buf + KB.len, s, add);
	KB.len += add;
	KB.buf[KB.len] = '\0';
	KB.caret_reset_at = now;
}

static void kb_backspace(double now)
{
	if (KB.len == 0)
		return;
	size_t i = KB.len - 1;
	while (i > 0 && ((unsigned char)KB.buf[i] & 0xC0u) == 0x80u)
		i--;
	KB.len = i;
	KB.buf[KB.len] = '\0';
	KB.caret_reset_at = now;
}

static void kb_toggle_lang(void)
{
	KB.alpha_layout = KB.alpha_layout == KB_RU ? KB_EN : KB_RU;
	KB.layout = KB.alpha_layout;
	kb_clamp_col();
}

static void kb_toggle_sym(void)
{
	KB.layout = KB.layout == KB_SYM ? KB.alpha_layout : KB_SYM;
	kb_clamp_col();
}

static void kb_open_titled(const char *initial, const char *title, double now)
{
	if (KB.open)
		return;
	snprintf(KB.title, sizeof KB.title, "%s", (title && title[0]) ? title : "Поиск по Яндекс Музыке");
	KB.open = 1;
	KB.result = 0;
	KB.shift = 0;
	KB.buf[0] = '\0';
	KB.len = 0;
	if (initial && initial[0]) {
		// Copy only complete UTF-8 sequences up to KB_MAX_BYTES.
		const unsigned char *p = (const unsigned char *)initial;
		while (*p) {
			size_t step = 1;
			if ((*p & 0xE0u) == 0xC0u && p[1])
				step = 2;
			else if ((*p & 0xF0u) == 0xE0u && p[1] && p[2])
				step = 3;
			else if ((*p & 0xF8u) == 0xF0u && p[1] && p[2] && p[3])
				step = 4;
			if (KB.len + step > KB_MAX_BYTES)
				break;
			memcpy(KB.buf + KB.len, p, step);
			KB.len += step;
			p += step;
		}
		KB.buf[KB.len] = '\0';
		// Match layout to the last letter of an existing query (Latin -> QWERTY, Cyrillic -> ЙЦУКЕН).
		for (size_t i = KB.len; i > 0; i--) {
			const unsigned char c = (unsigned char)KB.buf[i - 1];
			if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
				KB.alpha_layout = KB_EN;
				break;
			}
			if (c == 0xD0u || c == 0xD1u) {
				KB.alpha_layout = KB_RU;
				break;
			}
		}
	}
	KB.layout = KB.alpha_layout;
	KB.row = 2;
	KB.col = 4; // center of the middle letter row for shortest reach
	kb_clamp_col();
	KB.repeat_dir = 0;
	KB.next_dir_at = 0.0;
	KB.caret_reset_at = now;
	KB.prev_lt = 1;
	KB.prev_rt = 1;
	KB.wait_release_a = 1;
	KB.wait_release_x = 1;
	KB.next_bksp_at = now + 0.45;
}

static void kb_open(const char *initial, double now)
{
	kb_open_titled(initial, "Поиск по Яндекс Музыке", now);
}

static void kb_force_layout(KbLayout l)
{
	if (l != KB_EN && l != KB_RU)
		return;
	KB.alpha_layout = l;
	KB.layout = l;
	kb_clamp_col();
}

static void kb_move(int dx, int dy)
{
	KbCell cur_cells[KB_MAX_COLS];
	const int cur_n = kb_build_row(KB.layout, KB.shift, KB.row, 0.0f, 936.0f, cur_cells);
	if (KB.col >= cur_n)
		KB.col = cur_n - 1;
	if (dx != 0)
		KB.col = (KB.col + dx + cur_n) % cur_n;
	if (dy != 0) {
		const float cx = cur_cells[KB.col].x + cur_cells[KB.col].w * 0.5f;
		KB.row = (KB.row + dy + KB_ROWS) % KB_ROWS;
		KbCell nxt[KB_MAX_COLS];
		const int nxt_n = kb_build_row(KB.layout, KB.shift, KB.row, 0.0f, 936.0f, nxt);
		int best = 0;
		float best_d = 1e9f;
		for (int i = 0; i < nxt_n; i++) {
			const float d = fabsf((nxt[i].x + nxt[i].w * 0.5f) - cx);
			if (d < best_d) {
				best_d = d;
				best = i;
			}
		}
		KB.col = best;
	}
}

static void kb_activate_cell(double now)
{
	KbCell cells[KB_MAX_COLS];
	const int n = kb_build_row(KB.layout, KB.shift, KB.row, 0.0f, 936.0f, cells);
	if (KB.col < 0 || KB.col >= n)
		return;
	const KbCell *const c = &cells[KB.col];
	switch (c->act) {
	case KACT_CHAR:
		kb_append_utf8(c->label, now);
		if (KB.shift)
			KB.shift = 0;
		break;
	case KACT_SHIFT:
		KB.shift = !KB.shift;
		break;
	case KACT_LANG:
		kb_toggle_lang();
		break;
	case KACT_SYM:
		kb_toggle_sym();
		break;
	case KACT_SPACE:
		kb_append_utf8(" ", now);
		break;
	case KACT_BKSP:
		kb_backspace(now);
		break;
	case KACT_CLEAR:
		KB.len = 0;
		KB.buf[0] = '\0';
		KB.caret_reset_at = now;
		break;
	case KACT_SUBMIT:
		KB.open = 0;
		KB.result = 1;
		break;
	}
}

static void kb_update(const INPUT_GAMEPAD *gp, uint16_t pressed, double now)
{
	if (!KB.open)
		return;
	const uint16_t held = gp->buttons;
	if (!(held & INPUT_GAMEPAD_A))
		KB.wait_release_a = 0;
	if (!(held & INPUT_GAMEPAD_X))
		KB.wait_release_x = 0;

	if (pressed & INPUT_GAMEPAD_B) {
		KB.open = 0;
		KB.result = -1;
		return;
	}
	if (pressed & INPUT_GAMEPAD_START) {
		KB.open = 0;
		KB.result = 1;
		return;
	}

	const int lt = gp->left_trigger > 120;
	const int rt = gp->right_trigger > 120;
	const int lt_pressed = lt && !KB.prev_lt;
	const int rt_pressed = rt && !KB.prev_rt;
	KB.prev_lt = lt;
	KB.prev_rt = rt;

	if (lt_pressed || (pressed & (INPUT_GAMEPAD_LEFT_SHOULDER | INPUT_GAMEPAD_RIGHT_SHOULDER)))
		kb_toggle_lang();
	if (rt_pressed) {
		KB.len = 0;
		KB.buf[0] = '\0';
		KB.caret_reset_at = now;
	}
	if (pressed & INPUT_GAMEPAD_LEFT_THUMB)
		KB.shift = !KB.shift;
	if (pressed & INPUT_GAMEPAD_Y)
		kb_append_utf8(" ", now);
	if (!KB.wait_release_x) {
		if (pressed & INPUT_GAMEPAD_X) {
			kb_backspace(now);
			KB.next_bksp_at = now + 0.34;
		} else if ((held & INPUT_GAMEPAD_X) && now >= KB.next_bksp_at) {
			kb_backspace(now);
			KB.next_bksp_at = now + 0.065;
		}
	}

	// Combine D-pad and both analog sticks (with drift-safe deadzone) plus smooth hold-to-repeat.
	enum { DEAD = 14000 };
	int dir = 0;
	if ((held & INPUT_GAMEPAD_DPAD_LEFT) || gp->thumb_lx < -DEAD || gp->thumb_rx < -DEAD)
		dir |= 1;
	else if ((held & INPUT_GAMEPAD_DPAD_RIGHT) || gp->thumb_lx > DEAD || gp->thumb_rx > DEAD)
		dir |= 2;
	if ((held & INPUT_GAMEPAD_DPAD_UP) || gp->thumb_ly > DEAD || gp->thumb_ry > DEAD)
		dir |= 4;
	else if ((held & INPUT_GAMEPAD_DPAD_DOWN) || gp->thumb_ly < -DEAD || gp->thumb_ry < -DEAD)
		dir |= 8;

	if (dir == 0) {
		KB.repeat_dir = 0;
	} else if (dir != KB.repeat_dir || now >= KB.next_dir_at) {
		const int dx = (dir & 2) ? 1 : ((dir & 1) ? -1 : 0);
		const int dy = (dir & 8) ? 1 : ((dir & 4) ? -1 : 0);
		kb_move(dx, dy);
		KB.next_dir_at = now + (dir != KB.repeat_dir ? 0.34 : 0.075);
		KB.repeat_dir = dir;
	}

	if ((pressed & INPUT_GAMEPAD_A) && !KB.wait_release_a)
		kb_activate_cell(now);
}

static int kb_poll(char *query, size_t query_cap)
{
	if (KB.result == 0)
		return 0;
	const int r = KB.result;
	KB.result = 0;
	if (r == 1) {
		const char *s = KB.buf;
		while (*s == ' ')
			s++;
		size_t n = strlen(s);
		while (n > 0 && s[n - 1] == ' ')
			n--;
		if (n >= query_cap)
			n = query_cap > 0 ? query_cap - 1 : 0;
		if (query_cap > 0) {
			memcpy(query, s, n);
			query[n] = '\0';
		}
		xsdk_log_write("ym360: kb query: '%s'", query);
	}
	return r;
}

/* ---------------------------------------------------------------- app */

typedef enum {
	SCR_AUTH = 0,
	SCR_HOME,
	SCR_SEARCH,
	SCR_PLAYLISTS,
	SCR_CHARTS,
	SCR_WAVE,
	SCR_LIKES,
	SCR_SETTINGS,
	SCR_ARTIST,
	SCR_ALBUM,
	SCR_PLAYLIST,
} Screen;

// Single source of truth for both sidebar visual order and RB cycling.
enum { NAV_COUNT = 7 };
static const Screen NAV_ORDER[NAV_COUNT] = {
	SCR_SEARCH,
	SCR_HOME,
	SCR_WAVE,
	SCR_PLAYLISTS,
	SCR_CHARTS,
	SCR_LIKES,
	SCR_SETTINGS,
};

typedef enum { COVER_EMPTY = 0, COVER_QUEUED, COVER_READY, COVER_FAILED } CoverState;

typedef enum {
	PEND_NONE = 0,
	PEND_SEARCH,
	PEND_SEARCH_ARTISTS,
	PEND_ARTIST,
	PEND_ALBUM,
	PEND_PLAYLISTS,
	PEND_PLAYLIST,
	PEND_CHARTS,
	PEND_WAVE,
	PEND_WAVE_NEXT,
	PEND_LIKES,
	PEND_TRACK,
	PEND_FAVORITE,
	PEND_DISLIKE,
	PEND_FAVORITE_ARTIST,
	PEND_FAVORITE_PLAYLIST,
} PendingKind;

enum { NAV_HIST_MAX = 8, WAVE_RECENT_MAX = 192, WAVE_QUEUE_SEND_MAX = 48 };

typedef struct {
	char id[24];
	char key[48];
} WaveRecent;

typedef struct {
	Screen screen;
	int sel;
	int search_tab;
	int pl_tab;
	int artist_sel;
	int artist_focus;
	int artist_alb_sel;
	int artist_trk_sel;
	char id[24];
	char uid[32];
	char kind[24];
	char uuid[64];
	char title[192];
} NavEntry;

typedef enum { KB_PURPOSE_SEARCH = 0, KB_PURPOSE_LYRICS } KbPurpose;

typedef struct {
	int winter;           // 0 off, 1 winter theme
	int snow_level;       // 0 light, 1 medium, 2 blizzard
	int garland;          // 0 off, 1 warm twinkling garland in winter mode
	int adaptive_palette; // 1 tint player & lyrics from cover art, 0 neutral
	int animations;       // 1 smooth UI transitions/scrolling, 0 instant
	int seek_step_s;      // 5, 10, 15, or 30
	int seek_keep_pause;  // 1 stay paused when seeking, 0 auto-resume
	int speed_mode;       // 0 always (with dim 0 КБ/с), 1 while downloading, 2 hidden
	int lyrics_size;      // 0 small, 1 normal, 2 large, 3 huge
	int kb_default;       // 0 auto (detect/remember), 1 RU, 2 EN
	int theme_chosen;     // 0 show first-run theme picker on startup, 1 chosen/skipped
} Settings;

typedef struct {
	char url[400];
	XsdkTexture tex;
	CoverState state;
	uint32_t accent_top; // dark tinted player bar top color extracted from artwork
	uint32_t accent_bot; // slightly deeper bottom color
	uint64_t lru;
	double ready_at;     // timestamp when texture became COVER_READY (for smooth fade-in)
	double retry_after;  // earliest A.now to retry a COVER_FAILED entry
	uint8_t fail_count;  // consecutive failures for backoff
} Cover;

static struct {
	char token[512];
	int have_token;
	Screen screen;
	int home_sel;        // 0 My Wave hero, 1 Likes, 2 Charts, 3 Search, 4 Playlists row, 5 Favorite artists row
	int home_pl_sel;     // selected index inside the active Home playlists strip
	int home_pl_off;     // first visible index (window of 3) inside the active Home playlists strip
	int home_artist_sel; // selected index inside A.liked_artists
	int home_artist_off; // first visible index (window of 3) inside A.liked_artists
	int nav_focus;       // 1 while sidebar owns D-pad focus
	int nav_sel;         // index in NAV_ORDER
	int wave_mode;   // 1 while the active playback queue came from My Wave
	int queue_index;
	int repeat_mode; // 0 off, 1 current track, 2 current list
	int track_loading;
	int auto_advancing;
	int auto_skip_count;
	int wave_advancing;
	int end_handled; // prevents re-triggering auto-advance if the final track ends or fails repeatedly
	int err_handled; // prevents repeating the stream-error toast for the same failed playback session
	int net_state;   // 0 checking, 1 ok, -1 error

	// auth
	YmDeviceCode code;
	int have_code;
	double next_poll_at;
	double expires_at;
	double now;
	double prev_now;
	float dt;
	double play_started_at;

	// lists & search
	char query[256];
	YmTrackList list;
	YmTrackList charts_cache; // cached after visiting Charts for Home preview thumbnails
	YmTrackList likes_cache;  // cached "Мне нравится" (up to YM_MAX_TRACKS newest)
	YmLikedIds liked_ids;     // up to YM_MAX_LIKED_IDS liked track IDs for heart badges
	int likes_total;
	int likes_bg_requested;
	YmLikedIds disliked_ids;  // up to YM_MAX_LIKED_IDS disliked ("Не рекомендовать") track IDs
	int dislikes_bg_requested;
	YmArtistList liked_artists;     // up to YM_MAX_ARTISTS newest favorite artists for Home strip
	YmLikedIds liked_artist_ids;    // up to YM_MAX_LIKED_IDS favorite artist IDs for heart badges
	int liked_artists_total;
	int liked_artists_bg_requested;
	int sel;

	// dedicated playback queue (survives switching screens while a track is playing)
	YmTrackList play_queue;
	char wave_prefetch_id[24];
	int wave_prefetch_retries;
	YmWaveCtx wave_ctx;
	char wave_sid_started[128];
	WaveRecent wave_recent[WAVE_RECENT_MAX];
	int wave_recent_count;

	// foreground action deferred while cancelling a background transfer
	PendingKind pending_act;
	YmTrack pending_act_track;
	YmArtist pending_act_artist;
	int pending_act_liked;
	int pending_act_auto;
	char pending_act_source[48];
	char pending_act_id[24];
	int pending_act_pl_tab;
	YmPlaylist pending_act_pl;

	// dual-category search (0 = tracks, 1 = artists)
	int search_tab;
	int search_tab_focus;
	int artist_sel;
	YmArtistList search_artists;
	char search_tracks_q[256];
	char search_artists_q[256];

	// artist showcase page (SCR_ARTIST) & album page (SCR_ALBUM)
	char artist_want_id[24];
	char artist_want_name[128];
	YmArtistBrief artist;
	int artist_loaded;
	int artist_focus; // 0 = releases row, 1 = tracks list
	int artist_alb_sel;
	int artist_trk_sel;
	char album_want_id[24];
	char album_want_title[192];
	YmAlbum album_meta;
	YmTrackList album_tracks;
	int album_loaded;
	int album_sel;

	// playlists hub (SCR_PLAYLISTS) & playlist detail page (SCR_PLAYLIST)
	int pl_tab; // 0 personal ("Для вас"), 1 editorial ("Подборки"), 2 own+liked ("Мои"), 3 seasonal ("Новый год")
	int pl_tab_focus;
	YmPlaylistList pl_cache[YM_PL_COUNT];
	int pl_loaded[YM_PL_COUNT];
	int pl_sel[YM_PL_COUNT];
	int pl_bg_stage;     // index into home_pl_order(); YM_PL_COUNT = done (for Home playlists strip)
	int pl_bg_requested; // 1 while the current pl_bg_stage request has been submitted
	char pl_want_key[68];
	char pl_want_title[192];
	YmPlaylist pl_want_meta;
	YmPlaylist playlist_meta;
	YmTrackList playlist_tracks;
	int playlist_loaded;
	int playlist_sel;
	YmPlaylist pending_fav_playlist;

	// feat / multi-artist picker overlay (RT)
	int artist_pick_open;
	int artist_pick_sel;
	int artist_pick_count;
	YmArtistRef artist_pick_items[YM_MAX_TRACK_ARTISTS];

	// navigation back-stack for SCR_ARTIST / SCR_ALBUM
	NavEntry hist[NAV_HIST_MAX];
	int hist_len;

	// now playing
	int loaded;
	int current_preview;
	char current_source[48];
	YmTrack current;
	YmTrack pending_track;
	uint32_t track_req_seq; // incremented on every new track selection to discard stale JOB_TRACK results
	uint32_t pending_track_seq;
	YmTrack pending_favorite;
	YmTrack pending_dislike;
	int pending_dislike_fb_sent;
	YmArtist pending_fav_artist;
	uint32_t bar_top;
	uint32_t bar_bot;

	// active track listen telemetry (play-audio + My Wave feedback)
	char play_id[48];
	uint32_t play_counter;
	int play_from_wave;
	char play_wave_sid[128];
	char play_wave_batch[96];
	int play_reported;
	double play_accum_s;

	// hold Y for 1.0s to dislike/undislike a track (short tap likes/unlikes)
	int y_hold_active;
	int y_hold_fired;
	double y_hold_start;
	YmTrack y_hold_track;
	Screen y_hold_screen;
	int y_hold_lyrics;

	// transient toast / auth error
	char status[192];
	int status_is_error;
	double status_since;
	double status_until;

	// covers
	Cover covers[COVER_N];
	char cover_want[400];
	int cover_want_priority;
	uint64_t lru_clock;

	// lyrics overlay (LT) + karaoke full-width mode + manual LRCLIB search picker
	int lyrics_open;
	int lyrics_karaoke; // 1 full-width karaoke layout above the player bar

	// network throughput meter (all app HTTP downloads)
	uint64_t rx_last_bytes;
	double rx_last_at;
	double rx_bps;

	// analog sticks & triggers state outside the keyboard
	int prev_lt;
	int prev_rt;
	int ls_repeat_dir;
	double ls_next_dir_at;
	int rs_seek_dir;
	double rs_next_seek_at;
	int rs_skip_dir;
	KbPurpose kb_purpose;

	// lyrics viewer & manual LRCLIB search picker
	int lyrics_mode; // 0 viewer, 1 manual search picker
	int lyrics_state; // 0 idle, 1 loading, 2 ready, 3 not found, 4 error
	char lyrics_track_id[24];
	char lyrics_err[128];
	YmLyrics lyrics;
	uint32_t lyrics_gen;
	float lyrics_scroll_y;
	float lyrics_max_scroll;
	int lyrics_scroll_init;
	double lyrics_manual_until;
	int lyrics_search_state; // 0 idle, 1 searching, 2 ready, 3 error
	char lyrics_query[256];
	char lyrics_query_track_id[24];
	char lyrics_search_err[128];
	YmLyricSearch lyrics_hits;
	int lyrics_hit_sel;
	int lyrics_manual_req; // 0 none, 1 search lyrics_query, 2 fetch lyrics_pick_id

	// first-run theme picker overlay
	int theme_pick_open;
	int theme_pick_sel; // 0 dark, 1 winter
	int theme_pick_prev_winter;
	int theme_pick_pending;
	double theme_pick_opened_at;
	int lyrics_pick_id;
	uint32_t lyrics_req_seq;

	// persistent settings
	Settings cfg;
	int settings_sel;
} A;

static uint32_t frame_no;
static uint16_t previous_buttons;
static int passed_checks;
static int failed_checks;

static void check(const char *name, int ok)
{
	xsdk_log_write("%s: %s", ok ? "PASS" : "FAIL", name);
	if (ok)
		passed_checks++;
	else
		failed_checks++;
}

/* ----------------------------------------- experimental UI animations */
// Controlled by A.cfg.animations (default 1, toggleable live in Settings; clean build #10 backup in backup_b10/).

typedef struct {
	int init;
	uint32_t tag;
	int first_row;
	float scroll_y;
	float scroll_v;
	float sel_pos; // in list-local pixels (idx * pitch) so highlight rides synchronously with smooth scroll
	float sel_v;
	float sel_a;
} ListAnim;

static struct {
	int init;
	// screen transition
	Screen scr_prev;
	int hist_prev;
	char artist_prev[24];
	char album_prev[24];
	char playlist_prev[68];
	float scr_t;
	float scr_dx;
	float scr_dy;
	// search tab transition + sliding pill
	int stab_prev;
	float stab_t;
	float stab_dir;
	float stab_pill_x;
	float stab_pill_xv;
	float stab_pill_w;
	float stab_pill_wv;
	float stab_blend;
	int stab_pill_init;
	// playlists tab transition + sliding pill + 2-column grid scroll
	int ptab_prev;
	float ptab_t;
	float ptab_dir;
	float ptab_pill_x;
	float ptab_pill_xv;
	float ptab_pill_w;
	float ptab_pill_wv;
	float ptab_blend[YM_PL_COUNT];
	int ptab_pill_init;
	int pl_grid_init;
	int pl_grid_tab;
	int pl_grid_first_row;
	float pl_scroll_y;
	float pl_scroll_v;
	float pl_sel_x;
	float pl_sel_xv;
	float pl_sel_y;
	float pl_sel_yv;
	float pl_sel_a;
	// floating player bar + progress + adaptive wash smoothing
	float bar_vis;
	float play_frac;
	float buf_frac;
	float dl_frac;
	char play_track_id[24];
	float play_pulse;
	uint32_t list_wash;
	uint32_t artist_wash;
	int list_wash_init;
	int artist_wash_init;
	// sidebar sliding active/focus pills
	int side_init;
	float side_act_y;
	float side_act_v;
	float side_act_a;
	float side_foc_y;
	float side_foc_v;
	float side_foc_a;
	float side_item_t[NAV_COUNT];
	// home hero, 3 shortcut cards, 3 visible playlists & 3 favorite artist pills subtle hover lift (0..1)
	float home_hero;
	float home_hero_h;
	int home_hero_h_init;
	float home_card[3];
	float home_pl[3];
	float home_artist[3];
	// one-shot startup "Wave Bloom" intro (0..1 over INTRO_DUR_S; instant 1 when animations are off)
	int intro_init;
	float intro_t;
	// lists
	ListAnim track_list;
	ListAnim artist_list;
	ListAnim settings_list;
	ListAnim lyr_hits_list;
	// artist horizontal releases row
	int alb_init;
	uint32_t alb_tag;
	int alb_first;
	float alb_scroll_x;
	float alb_scroll_v;
	float alb_sel_pos;
	float alb_sel_v;
	float alb_sel_a;
	// overlays (0 = hidden, 1 = shown; rendered while > 0.005 so closing animates too)
	float lyrics_vis;
	float lyrics_karaoke;
	float kb_vis;
	int kb_was_open;
	int kb_cur_init;
	float kb_x, kb_y, kb_w, kb_h;
	float kb_xv, kb_yv, kb_wv, kb_hv;
	float pick_vis;
	int pick_was_open;
	float pick_sel_y;
	float pick_sel_v;
	// first-run theme picker overlay
	float theme_pick_vis;
	float theme_pick_pos;
	// time-integrated snow physics (smooth acceleration into blizzard, 50/60 Hz independent)
	int snow_init;
	float snow_storm;
	float snow_wind;
	double snow_phase_y;
	double snow_phase_x;
	float snow_sway_t;
} AN;

static uint32_t anim_str_hash(const char *s)
{
	uint32_t h = 2166136261u;
	if (!s)
		return h;
	while (*s) {
		h ^= (uint8_t)(*s++);
		h *= 16777619u;
	}
	return h;
}

static float anim_ease_out(float t)
{
	if (t <= 0.0f)
		return 0.0f;
	if (t >= 1.0f)
		return 1.0f;
	const float u = 1.0f - t;
	return 1.0f - u * u * u;
}

static float anim_ease_out4(float t)
{
	if (t <= 0.0f)
		return 0.0f;
	if (t >= 1.0f)
		return 1.0f;
	const float u = 1.0f - t;
	const float u2 = u * u;
	return 1.0f - u2 * u2;
}

static float anim_ease_back(float t)
{
	if (t <= 0.0f)
		return 0.0f;
	if (t >= 1.0f)
		return 1.0f;
	const float c1 = 1.35f;
	const float c3 = c1 + 1.0f;
	const float u = t - 1.0f;
	return 1.0f + c3 * u * u * u + c1 * u * u;
}

#ifndef YM_STARTUP_ANIM
#define YM_STARTUP_ANIM 1 // set to 0 to cleanly disable the startup "Wave Bloom" intro
#endif

#define INTRO_DUR_S 3.00f

static float intro_prog(float s0, float s1)
{
	if (!YM_STARTUP_ANIM || !A.cfg.animations || AN.intro_t >= 1.0f || s1 <= s0)
		return 1.0f;
	const float t_s = AN.intro_t * INTRO_DUR_S;
	if (t_s <= s0)
		return 0.0f;
	if (t_s >= s1)
		return 1.0f;
	return (t_s - s0) / (s1 - s0);
}

// Critically damped spring (Game Programming Gems 4, SmoothDamp): soft start, silky settle, zero overshoot.
static void anim_spring(float *cur, float *vel, float target, float smooth_time, float snap)
{
	if (!A.cfg.animations || A.dt <= 0.0f || smooth_time <= 0.0001f) {
		*cur = target;
		*vel = 0.0f;
		return;
	}
	const float omega = 2.0f / smooth_time;
	const float x = omega * A.dt;
	const float decay = 1.0f / (1.0f + x + 0.48f * x * x + 0.235f * x * x * x);
	const float diff = *cur - target;
	const float tmp = (*vel + omega * diff) * A.dt;
	*vel = (*vel - omega * tmp) * decay;
	float out = target + (diff + tmp) * decay;
	if ((target - *cur > 0.0f) == (out > target)) {
		out = target;
		*vel = 0.0f;
	} else if (fabsf(out - target) <= snap && fabsf(*vel) <= snap * 4.0f) {
		out = target;
		*vel = 0.0f;
	}
	*cur = out;
}

static float anim_damp(float cur, float target, float speed, float snap)
{
	if (!A.cfg.animations || A.dt <= 0.0f)
		return target;
	const float k = 1.0f - expf(-speed * A.dt);
	const float v = cur + (target - cur) * k;
	return fabsf(v - target) <= snap ? target : v;
}

static float anim_step_t(float cur, float dur_s)
{
	if (!A.cfg.animations || dur_s <= 0.0f)
		return 1.0f;
	cur += A.dt / dur_s;
	return cur >= 1.0f ? 1.0f : cur;
}

static uint32_t anim_damp_argb(uint32_t cur, uint32_t target, float speed)
{
	if (!A.cfg.animations || A.dt <= 0.0f || cur == target)
		return target;
	const float k = 1.0f - expf(-speed * A.dt);
	return ui_lerp_argb(cur, target, k < 0.04f ? 0.04f : k);
}

static float ui_panel_bottom(uint32_t h)
{
	return (float)h - (float)SHELL_PAD - ((float)BAR_H + (float)BAR_GAP) * AN.bar_vis;
}

static void anim_update(void)
{
	if (!AN.init) {
		AN.init = 1;
		AN.scr_prev = A.screen;
		AN.hist_prev = A.hist_len;
		snprintf(AN.artist_prev, sizeof AN.artist_prev, "%s", A.artist_want_id);
		snprintf(AN.album_prev, sizeof AN.album_prev, "%s", A.album_want_id);
		snprintf(AN.playlist_prev, sizeof AN.playlist_prev, "%s", A.pl_want_key);
		AN.scr_t = 1.0f;
		AN.stab_prev = A.search_tab;
		AN.stab_t = 1.0f;
		AN.ptab_prev = A.pl_tab;
		AN.ptab_t = 1.0f;
		AN.bar_vis = (A.loaded || A.track_loading) ? 1.0f : 0.0f;
		AN.lyrics_vis = A.lyrics_open ? 1.0f : 0.0f;
		AN.lyrics_karaoke = A.lyrics_karaoke ? 1.0f : 0.0f;
		AN.kb_vis = KB.open ? 1.0f : 0.0f;
		AN.pick_vis = A.artist_pick_open ? 1.0f : 0.0f;
		AN.theme_pick_vis = A.theme_pick_open ? 1.0f : 0.0f;
		AN.theme_pick_pos = (float)A.theme_pick_sel;
		AN.intro_init = 1;
		AN.intro_t = (YM_STARTUP_ANIM && A.cfg.animations) ? 0.0f : 1.0f;
	}
	if (!YM_STARTUP_ANIM || !A.cfg.animations)
		AN.intro_t = 1.0f;
	else if (AN.intro_t < 1.0f)
		AN.intro_t = anim_step_t(AN.intro_t, INTRO_DUR_S);

	const int id_changed =
		(A.screen == SCR_ARTIST && strcmp(AN.artist_prev, A.artist_want_id) != 0) ||
		(A.screen == SCR_ALBUM && strcmp(AN.album_prev, A.album_want_id) != 0) ||
		(A.screen == SCR_PLAYLIST && strcmp(AN.playlist_prev, A.pl_want_key) != 0);
	if (A.screen != AN.scr_prev || id_changed) {
		if (A.hist_len > AN.hist_prev) {
			AN.scr_dx = 22.0f;
			AN.scr_dy = 0.0f;
		} else if (A.hist_len < AN.hist_prev) {
			AN.scr_dx = -22.0f;
			AN.scr_dy = 0.0f;
		} else {
			AN.scr_dx = 0.0f;
			AN.scr_dy = 12.0f;
		}
		AN.scr_t = A.cfg.animations ? 0.0f : 1.0f;
		AN.scr_prev = A.screen;
		AN.hist_prev = A.hist_len;
		snprintf(AN.artist_prev, sizeof AN.artist_prev, "%s", A.artist_want_id);
		snprintf(AN.album_prev, sizeof AN.album_prev, "%s", A.album_want_id);
		snprintf(AN.playlist_prev, sizeof AN.playlist_prev, "%s", A.pl_want_key);
	} else {
		AN.scr_t = anim_step_t(AN.scr_t, 0.24f);
	}

	if (A.pl_tab != AN.ptab_prev) {
		AN.ptab_dir = A.pl_tab > AN.ptab_prev ? 1.0f : -1.0f;
		AN.ptab_t = (A.cfg.animations && A.screen == SCR_PLAYLISTS) ? 0.0f : 1.0f;
		AN.ptab_prev = A.pl_tab;
	} else {
		AN.ptab_t = anim_step_t(AN.ptab_t, 0.18f);
	}

	if (A.search_tab != AN.stab_prev) {
		AN.stab_dir = A.search_tab > AN.stab_prev ? 1.0f : -1.0f;
		AN.stab_t = (A.cfg.animations && A.screen == SCR_SEARCH) ? 0.0f : 1.0f;
		AN.stab_prev = A.search_tab;
	} else {
		AN.stab_t = anim_step_t(AN.stab_t, 0.20f);
	}

	const float want_bar = (A.loaded || A.track_loading) ? 1.0f : 0.0f;
	AN.bar_vis = anim_damp(AN.bar_vis, want_bar, 12.5f, 0.002f);
	AN.lyrics_vis = anim_damp(AN.lyrics_vis, (A.lyrics_open && A.screen != SCR_AUTH) ? 1.0f : 0.0f, 14.5f, 0.002f);
	AN.lyrics_karaoke = anim_damp(
		AN.lyrics_karaoke, (A.lyrics_open && A.lyrics_karaoke && A.screen != SCR_AUTH) ? 1.0f : 0.0f, 13.0f, 0.002f);

	if (KB.open && !AN.kb_was_open)
		AN.kb_cur_init = 0;
	AN.kb_was_open = KB.open;
	AN.kb_vis = anim_damp(AN.kb_vis, KB.open ? 1.0f : 0.0f, 16.0f, 0.002f);

	if (A.artist_pick_open && !AN.pick_was_open) {
		AN.pick_sel_y = (float)A.artist_pick_sel * 48.0f;
		AN.pick_sel_v = 0.0f;
	}
	AN.pick_was_open = A.artist_pick_open;
	AN.pick_vis = anim_damp(AN.pick_vis, A.artist_pick_open ? 1.0f : 0.0f, 17.0f, 0.002f);
	AN.theme_pick_vis = anim_damp(AN.theme_pick_vis, A.theme_pick_open ? 1.0f : 0.0f, 13.0f, 0.002f);
	AN.theme_pick_pos = anim_damp(AN.theme_pick_pos, (float)A.theme_pick_sel, 14.0f, 0.002f);
	AN.play_pulse = anim_damp(AN.play_pulse, 0.0f, 9.0f, 0.005f);

	// Smoothly ramp snow fall & wind speeds so "Метель" feels brisk and toggling levels never teleports flakes.
	const float tgt_storm = A.cfg.snow_level == 2 ? 3.85f : (A.cfg.snow_level == 0 ? 0.72f : 1.25f);
	const float tgt_wind = A.cfg.snow_level == 2 ? 240.0f : (A.cfg.snow_level == 0 ? 10.0f : 30.0f);
	const float tgt_sway = A.cfg.snow_level == 2 ? 2.80f : (A.cfg.snow_level == 0 ? 0.90f : 1.25f);
	if (!AN.snow_init) {
		AN.snow_init = 1;
		AN.snow_storm = tgt_storm;
		AN.snow_wind = tgt_wind;
	} else {
		AN.snow_storm = anim_damp(AN.snow_storm, tgt_storm, 3.4f, 0.005f);
		AN.snow_wind = anim_damp(AN.snow_wind, tgt_wind, 3.4f, 0.05f);
	}
	if (A.cfg.winter) {
		AN.snow_phase_y += (double)A.dt * (double)AN.snow_storm;
		AN.snow_phase_x += (double)A.dt * (double)AN.snow_wind;
		AN.snow_sway_t = (float)fmod((double)AN.snow_sway_t + (double)A.dt * (double)tgt_sway, 6283.185);
	}
}

static void anim_panel_push(float panel_x, float panel_y, float panel_w, float panel_h)
{
	ui_clip_push((int32_t)panel_x + 1, (int32_t)panel_y + 1, (int32_t)panel_w - 2, (int32_t)panel_h - 2);
	float dx = 0.0f;
	float dy = 0.0f;
	float alpha = 1.0f;
	if (A.cfg.animations && AN.scr_t < 0.999f) {
		const float e = anim_ease_out4(AN.scr_t);
		const float inv = 1.0f - e;
		dx += AN.scr_dx * inv;
		dy += AN.scr_dy * inv;
		alpha *= 0.15f + 0.85f * e;
	}
	if (A.cfg.animations && AN.intro_t < 0.999f) {
		const float ie = anim_ease_out4(intro_prog(2.28f, 2.86f));
		dy += (1.0f - ie) * 18.0f;
		alpha *= ie;
	}
	if (fabsf(dx) < 0.08f)
		dx = 0.0f;
	if (fabsf(dy) < 0.08f)
		dy = 0.0f;
	ui_xform_push(dx, dy, alpha);
}

static void anim_panel_pop(void)
{
	ui_xform_pop();
	ui_clip_pop();
}

static void anim_list_step(ListAnim *la, uint32_t tag, int count, int sel, int show_sel, int rows, float pitch)
{
	if (count <= 0) {
		la->init = 0;
		la->sel_a = anim_damp(la->sel_a, 0.0f, 20.0f, 0.005f);
		return;
	}
	if (sel < 0)
		sel = 0;
	if (sel >= count)
		sel = count - 1;
	const int max_first = count > rows ? count - rows : 0;
	if (!la->init || la->tag != tag) {
		la->init = 1;
		la->tag = tag;
		la->first_row = sel >= rows ? sel - rows + 1 : 0;
		if (la->first_row > max_first)
			la->first_row = max_first;
		la->scroll_y = (float)la->first_row * pitch;
		la->scroll_v = 0.0f;
		la->sel_pos = (float)sel * pitch;
		la->sel_v = 0.0f;
		la->sel_a = show_sel ? 1.0f : 0.0f;
		return;
	}
	if (sel < la->first_row)
		la->first_row = sel;
	else if (sel >= la->first_row + rows)
		la->first_row = sel - rows + 1;
	if (la->first_row > max_first)
		la->first_row = max_first;
	if (la->first_row < 0)
		la->first_row = 0;
	anim_spring(&la->scroll_y, &la->scroll_v, (float)la->first_row * pitch, 0.082f, 0.15f);
	anim_spring(&la->sel_pos, &la->sel_v, (float)sel * pitch, 0.060f, 0.15f);
	la->sel_a = anim_damp(la->sel_a, show_sel ? 1.0f : 0.0f, 16.0f, 0.005f);
}

static void set_status_ex(int is_error, const char *fmt, va_list args)
{
	vsnprintf(A.status, sizeof A.status, fmt, args);
	A.status_is_error = is_error;
	A.status_since = A.now;
	A.status_until = A.now + (is_error ? 5.5 : 3.4);
}

static void set_status(const char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	set_status_ex(0, fmt, args);
	va_end(args);
}

static void set_error(const char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	set_status_ex(1, fmt, args);
	va_end(args);
}

static double now_seconds(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void token_load(void)
{
	FILE *const f = fopen("ymusic_token.txt", "rb");
	if (!f) {
		xsdk_log_write("ym360: no token file yet");
		return;
	}
	size_t n = fread(A.token, 1, sizeof A.token - 1, f);
	fclose(f);
	while (n && (A.token[n - 1] == '\n' || A.token[n - 1] == '\r' || A.token[n - 1] == ' '))
		n--;
	A.token[n] = '\0';
	A.have_token = n > 0;
	xsdk_log_write("ym360: token file: %s", A.have_token ? "read" : "empty");
}

static void token_save(void)
{
	FILE *const f = fopen("ymusic_token.txt", "wb");
	if (!f) {
		set_error("не удалось сохранить токен");
		return;
	}
	fprintf(f, "%s\n", A.token);
	fclose(f);
	xsdk_log_write("ym360: token saved");
}

static void settings_defaults(void)
{
	A.cfg = (Settings){
		.winter = 0,
		.snow_level = 1,
		.garland = 1,
		.adaptive_palette = 1,
		.animations = 1,
		.seek_step_s = 10,
		.seek_keep_pause = 1,
		.speed_mode = 0,
		.lyrics_size = 1,
		.kb_default = 0,
		.theme_chosen = 0,
	};
}

static void settings_clamp(void)
{
	A.cfg.winter = A.cfg.winter ? 1 : 0;
	if (A.cfg.snow_level < 0 || A.cfg.snow_level > 2)
		A.cfg.snow_level = 1;
	A.cfg.garland = A.cfg.garland ? 1 : 0;
	A.cfg.adaptive_palette = A.cfg.adaptive_palette ? 1 : 0;
	A.cfg.animations = A.cfg.animations ? 1 : 0;
	if (A.cfg.seek_step_s != 5 && A.cfg.seek_step_s != 10 && A.cfg.seek_step_s != 15 && A.cfg.seek_step_s != 30)
		A.cfg.seek_step_s = 10;
	A.cfg.seek_keep_pause = A.cfg.seek_keep_pause ? 1 : 0;
	if (A.cfg.speed_mode < 0 || A.cfg.speed_mode > 2)
		A.cfg.speed_mode = 0;
	if (A.cfg.lyrics_size < 0 || A.cfg.lyrics_size > 3)
		A.cfg.lyrics_size = 1;
	if (A.cfg.kb_default < 0 || A.cfg.kb_default > 2)
		A.cfg.kb_default = 0;
	A.cfg.theme_chosen = A.cfg.theme_chosen ? 1 : 0;
	if (A.repeat_mode < 0 || A.repeat_mode > 2)
		A.repeat_mode = 0;
}

static void settings_save(void)
{
	settings_clamp();
	FILE *const f = fopen("ymusic_settings.cfg", "wb");
	if (!f) {
		xsdk_log_write("ym360: failed to save settings");
		return;
	}
	fprintf(f,
		"winter=%d\n"
		"snow_level=%d\n"
		"garland=%d\n"
		"adaptive_palette=%d\n"
		"animations=%d\n"
		"seek_step_s=%d\n"
		"seek_keep_pause=%d\n"
		"speed_mode=%d\n"
		"lyrics_size=%d\n"
		"kb_default=%d\n"
		"theme_chosen=%d\n"
		"repeat_mode=%d\n",
		A.cfg.winter, A.cfg.snow_level, A.cfg.garland, A.cfg.adaptive_palette, A.cfg.animations, A.cfg.seek_step_s,
		A.cfg.seek_keep_pause, A.cfg.speed_mode, A.cfg.lyrics_size, A.cfg.kb_default, A.cfg.theme_chosen,
		A.repeat_mode);
	fclose(f);
}

static void settings_load(void)
{
	settings_defaults();
	FILE *const f = fopen("ymusic_settings.cfg", "rb");
	if (!f)
		return;
	char line[128];
	while (fgets(line, (int)sizeof line, f)) {
		char *eq = strchr(line, '=');
		if (!eq)
			continue;
		*eq = '\0';
		const int val = (int)strtol(eq + 1, NULL, 10);
		if (strcmp(line, "winter") == 0)
			A.cfg.winter = val;
		else if (strcmp(line, "snow_level") == 0)
			A.cfg.snow_level = val;
		else if (strcmp(line, "garland") == 0)
			A.cfg.garland = val;
		else if (strcmp(line, "adaptive_palette") == 0)
			A.cfg.adaptive_palette = val;
		else if (strcmp(line, "animations") == 0)
			A.cfg.animations = val;
		else if (strcmp(line, "seek_step_s") == 0)
			A.cfg.seek_step_s = val;
		else if (strcmp(line, "seek_keep_pause") == 0)
			A.cfg.seek_keep_pause = val;
		else if (strcmp(line, "speed_mode") == 0)
			A.cfg.speed_mode = val;
		else if (strcmp(line, "lyrics_size") == 0)
			A.cfg.lyrics_size = val;
		else if (strcmp(line, "kb_default") == 0)
			A.cfg.kb_default = val;
		else if (strcmp(line, "theme_chosen") == 0)
			A.cfg.theme_chosen = val;
		else if (strcmp(line, "repeat_mode") == 0)
			A.repeat_mode = val;
	}
	fclose(f);
	settings_clamp();
	xsdk_log_write("ym360: settings loaded (winter=%d snow=%d step=%ds)", A.cfg.winter, A.cfg.snow_level,
		A.cfg.seek_step_s);
}

static void seek_by(int dir)
{
	if (!A.loaded || A.track_loading)
		return;
	const int step_ms = A.cfg.seek_step_s > 0 ? A.cfg.seek_step_s * 1000 : 10000;
	const int cur_ms = player_position_ms();
	const int want_ms = cur_ms + dir * step_ms;
	const int actual_ms = player_seek_ms(want_ms);
	if (dir > 0 && player_is_streaming() && actual_ms + 800 < want_ms) {
		const int bms = player_buffered_ms();
		const int secs = (bms > 0 ? bms : 0) / 1000;
		set_status("Загружено до %d:%02d", secs / 60, secs % 60);
	}
	if (!A.cfg.seek_keep_pause)
		player_resume();
	A.lyrics_manual_until = 0.0;
}

/* -------------------------------------------------------------- covers */

// Extracts a rich, dark-adapted tint pair (top/bottom) from album art for the floating player bar,
// mirroring Yandex Music desktop's adaptive player bar while keeping crisp contrast for white text.
static void compute_cover_accent(const unsigned char *px, int w, int h, uint32_t *out_top, uint32_t *out_bot)
{
	double sr = 0.0;
	double sg = 0.0;
	double sb = 0.0;
	double sw = 0.0;
	const int step = (w * h > 16000) ? 4 : 2;
	for (int y = 0; y < h; y += step) {
		for (int x = 0; x < w; x += step) {
			const unsigned char *const p = &px[((size_t)y * (size_t)w + (size_t)x) * 4u];
			const int r = p[0];
			const int g = p[1];
			const int b = p[2];
			const int mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
			const int mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
			if (mx < 30 || mn > 232)
				continue;
			const double sat = (double)(mx - mn) / (double)mx;
			const double lum_w = (mx > 60 && mx < 225) ? 1.0 : 0.45;
			const double wt = (0.06 + sat * sat * 2.8) * lum_w;
			sr += (double)r * wt;
			sg += (double)g * wt;
			sb += (double)b * wt;
			sw += wt;
		}
	}
	if (sw < 1.0) {
		*out_top = UIM_BAR;
		*out_bot = UIM_BAR_DARK;
		return;
	}
	float r = (float)(sr / sw);
	float g = (float)(sg / sw);
	float b = (float)(sb / sw);
	const float avg = (r + g + b) / 3.0f;
	// Gently boost saturation for vivid yet moody Yandex-style bar tinting.
	r = avg + (r - avg) * 1.28f;
	g = avg + (g - avg) * 1.28f;
	b = avg + (b - avg) * 1.28f;
	if (r < 0.0f)
		r = 0.0f;
	if (g < 0.0f)
		g = 0.0f;
	if (b < 0.0f)
		b = 0.0f;
	const float mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
	const float mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
	if (mx < 1.0f || (mx - mn) < 12.0f) {
		*out_top = UIM_BAR;
		*out_bot = UIM_BAR_DARK;
		return;
	}
	// Normalize into a sleek dark band: max channel ~78 top, ~50 bottom, mixed lightly with dark slate.
	const float scale_top = 76.0f / mx;
	const float tr = 12.0f + r * scale_top * 0.86f;
	const float tg = 12.0f + g * scale_top * 0.86f;
	const float tb = 14.0f + b * scale_top * 0.86f;
	const float br = tr * 0.68f;
	const float bg = tg * 0.68f;
	const float bb = tb * 0.70f;
	*out_top = ui_argb(0xFFu, (uint32_t)tr, (uint32_t)tg, (uint32_t)tb);
	*out_bot = ui_argb(0xFFu, (uint32_t)br, (uint32_t)bg, (uint32_t)bb);
}


static void cover_retry_failed(void)
{
	for (int i = 0; i < COVER_N; i++) {
		if (A.covers[i].state == COVER_FAILED) {
			A.covers[i].state = COVER_EMPTY;
			A.covers[i].url[0] = '\0';
			A.covers[i].fail_count = 0;
			A.covers[i].retry_after = 0.0;
		}
	}
}

static void cover_mark_failed(Cover *c)
{
	c->state = COVER_FAILED;
	if (c->fail_count < 3u)
		c->fail_count++;
	const double wait_s = c->fail_count == 1u ? 2.0 : (c->fail_count == 2u ? 6.0 : 20.0);
	c->retry_after = A.now + wait_s;
}

static const XsdkTexture *cover_find_size(
	const char *uri, const char *size, int priority, uint32_t *accent_top, uint32_t *accent_bot)
{
	char url[400];
	ym_cover_url(uri, size, url, sizeof url);
	if (!url[0])
		return NULL;
	for (int i = 0; i < COVER_N; i++) {
		if (A.covers[i].url[0] && strcmp(A.covers[i].url, url) == 0) {
			if (A.covers[i].state == COVER_READY) {
				A.covers[i].lru = ++A.lru_clock;
				if (accent_top)
					*accent_top = A.covers[i].accent_top;
				if (accent_bot)
					*accent_bot = A.covers[i].accent_bot;
				return &A.covers[i].tex;
			}
			if (A.covers[i].state == COVER_FAILED && A.covers[i].fail_count < 3u && A.now >= A.covers[i].retry_after)
				break; // eligible for automatic retry; keep slot so fail_count is preserved in cover_service
			return NULL;
		}
	}
	if (!A.cover_want[0] || priority > A.cover_want_priority) {
		snprintf(A.cover_want, sizeof A.cover_want, "%s", url);
		A.cover_want_priority = priority;
	}
	return NULL;
}

static const XsdkTexture *cover_find_impl(const char *uri, int priority, uint32_t *accent_top, uint32_t *accent_bot)
{
	// 100x100 JPEGs (~3 KB each) download ~3x faster and avoid bilinear aliasing on 40-54 px thumbnails.
	return cover_find_size(uri, "100x100", priority, accent_top, accent_bot);
}

static const XsdkTexture *cover_find_ex(const char *uri, uint32_t *accent_top, uint32_t *accent_bot)
{
	return cover_find_impl(uri, 1, accent_top, accent_bot);
}

static const XsdkTexture *cover_find_hd(const char *uri, uint32_t *accent_top, uint32_t *accent_bot)
{
	// Hero art (artist avatar, album cover) outranks player bar and list thumbnails.
	return cover_find_size(uri, "200x200", 2, accent_top, accent_bot);
}

static const XsdkTexture *cover_find(const char *uri)
{
	return cover_find_impl(uri, 0, NULL, NULL);
}

static void cover_service(void)
{
	if (!A.cover_want[0] || A.pending_act != PEND_NONE || worker_busy())
		return;
	worker_lock();
	int slot = -1;
	uint8_t prev_fails = 0;
	for (int i = 0; i < COVER_N; i++)
		if (A.covers[i].state == COVER_FAILED && A.covers[i].url[0] &&
			strcmp(A.covers[i].url, A.cover_want) == 0) {
			slot = i;
			prev_fails = A.covers[i].fail_count;
			break;
		}
	if (slot < 0) {
		for (int i = 0; i < COVER_N; i++)
			if (A.covers[i].state == COVER_EMPTY) {
				slot = i;
				break;
			}
	}
	if (slot < 0) {
		for (int i = 0; i < COVER_N; i++)
			if (A.covers[i].state == COVER_FAILED) {
				slot = i;
				break;
			}
	}
	if (slot < 0) {
		uint64_t oldest = ~0ull;
		for (int i = 0; i < COVER_N; i++)
			if (A.covers[i].lru < oldest) {
				oldest = A.covers[i].lru;
				slot = i;
			}
	}
	if (slot >= 0) {
		if (A.covers[slot].state == COVER_READY) {
			xsdk_gpu_wait(xsdk_gpu_fence(), 1000);
			xsdk_texture_free(&A.covers[slot].tex);
		}
		memset(&A.covers[slot], 0, sizeof A.covers[slot]);
		snprintf(A.covers[slot].url, sizeof A.covers[slot].url, "%s", A.cover_want);
		A.covers[slot].state = COVER_QUEUED;
		A.covers[slot].fail_count = prev_fails;
		snprintf(W.cover_url, sizeof W.cover_url, "%s", A.cover_want);
		worker_submit_locked(JOB_COVER);
		A.cover_want[0] = '\0';
		A.cover_want_priority = 0;
	}
	worker_unlock();
}

static void cover_finish(const uint32_t *argb, int w, int h, uint32_t acc_top, uint32_t acc_bot, int ok)
{
	int slot = -1;
	for (int i = 0; i < COVER_N; i++)
		if (A.covers[i].state == COVER_QUEUED) {
			slot = i;
			break;
		}
	if (slot < 0)
		return;
	if (!ok || !argb || w <= 0 || h <= 0) {
		cover_mark_failed(&A.covers[slot]);
		return;
	}
	XsdkTexture tex;
	const NTSTATUS tex_st = xsdk_texture_create(&tex, XSDK_FORMAT_A8R8G8B8, (uint32_t)w, (uint32_t)h, 1, true);
	if (!NT_SUCCESS(tex_st)) {
		xsdk_log_write("ym360: cover texture create fail: 0x%08X", (unsigned)tex_st);
		cover_mark_failed(&A.covers[slot]);
		return;
	}
	xsdk_texture_upload(&tex, 0, argb, (uint32_t)w * 4u);
	xsdk_gpu_invalidate(tex.address, tex.size_bytes);
	A.covers[slot].tex = tex;
	A.covers[slot].accent_top = acc_top;
	A.covers[slot].accent_bot = acc_bot;
	A.covers[slot].state = COVER_READY;
	A.covers[slot].fail_count = 0;
	A.covers[slot].retry_after = 0.0;
	A.covers[slot].lru = ++A.lru_clock;
	A.covers[slot].ready_at = A.now;
}

/* ------------------------------------------------------ likes & queue */

static int liked_ids_has(const char *id)
{
	if (!A.liked_ids.valid || !id || !id[0])
		return 0;
	for (int i = 0; i < A.liked_ids.count; i++)
		if (strcmp(A.liked_ids.ids[i], id) == 0)
			return 1;
	return 0;
}

static void liked_ids_set(const char *id, int liked)
{
	if (!A.liked_ids.valid || !id || !id[0])
		return;
	int found = -1;
	for (int i = 0; i < A.liked_ids.count; i++)
		if (strcmp(A.liked_ids.ids[i], id) == 0) {
			found = i;
			break;
		}
	if (liked && found < 0) {
		if (A.liked_ids.count < YM_MAX_LIKED_IDS)
			snprintf(A.liked_ids.ids[A.liked_ids.count++], sizeof A.liked_ids.ids[0], "%s", id);
		A.liked_ids.total++;
		A.likes_total = A.liked_ids.total;
	} else if (!liked && found >= 0) {
		memmove(&A.liked_ids.ids[found], &A.liked_ids.ids[found + 1],
			(size_t)(A.liked_ids.count - found - 1) * sizeof A.liked_ids.ids[0]);
		A.liked_ids.count--;
		if (A.liked_ids.total > 0)
			A.liked_ids.total--;
		A.likes_total = A.liked_ids.total;
	}
}

static int disliked_ids_has(const char *id)
{
	if (!A.disliked_ids.valid || !id || !id[0])
		return 0;
	for (int i = 0; i < A.disliked_ids.count; i++)
		if (strcmp(A.disliked_ids.ids[i], id) == 0)
			return 1;
	return 0;
}

static void disliked_ids_set(const char *id, int disliked)
{
	if (!id || !id[0])
		return;
	if (!A.disliked_ids.valid) {
		A.disliked_ids.count = 0;
		A.disliked_ids.total = 0;
		A.disliked_ids.valid = 1;
	}
	int found = -1;
	for (int i = 0; i < A.disliked_ids.count; i++)
		if (strcmp(A.disliked_ids.ids[i], id) == 0) {
			found = i;
			break;
		}
	if (disliked && found < 0) {
		if (A.disliked_ids.count < YM_MAX_LIKED_IDS)
			snprintf(A.disliked_ids.ids[A.disliked_ids.count++], sizeof A.disliked_ids.ids[0], "%s", id);
		A.disliked_ids.total++;
	} else if (!disliked && found >= 0) {
		memmove(&A.disliked_ids.ids[found], &A.disliked_ids.ids[found + 1],
			(size_t)(A.disliked_ids.count - found - 1) * sizeof A.disliked_ids.ids[0]);
		A.disliked_ids.count--;
		if (A.disliked_ids.total > 0)
			A.disliked_ids.total--;
	}
}

static void apply_likes_to_list(YmTrackList *list)
{
	for (int i = 0; i < list->count; i++) {
		if (A.liked_ids.valid)
			list->items[i].liked = liked_ids_has(list->items[i].id);
		if (A.disliked_ids.valid)
			list->items[i].disliked = disliked_ids_has(list->items[i].id);
	}
}

static void sync_dislike_flags(const char *id, int disliked)
{
	if (!id || !id[0])
		return;
	if (A.loaded && !strcmp(A.current.id, id))
		A.current.disliked = disliked;
	if (A.track_loading && !strcmp(A.pending_track.id, id))
		A.pending_track.disliked = disliked;
	for (int i = 0; i < A.list.count; i++)
		if (!strcmp(A.list.items[i].id, id))
			A.list.items[i].disliked = disliked;
	for (int i = 0; i < A.charts_cache.count; i++)
		if (!strcmp(A.charts_cache.items[i].id, id))
			A.charts_cache.items[i].disliked = disliked;
	for (int i = 0; i < A.play_queue.count; i++)
		if (!strcmp(A.play_queue.items[i].id, id))
			A.play_queue.items[i].disliked = disliked;
	for (int i = 0; i < A.likes_cache.count; i++)
		if (!strcmp(A.likes_cache.items[i].id, id))
			A.likes_cache.items[i].disliked = disliked;
	for (int i = 0; i < A.artist.tracks.count; i++)
		if (!strcmp(A.artist.tracks.items[i].id, id))
			A.artist.tracks.items[i].disliked = disliked;
	for (int i = 0; i < A.album_tracks.count; i++)
		if (!strcmp(A.album_tracks.items[i].id, id))
			A.album_tracks.items[i].disliked = disliked;
	for (int i = 0; i < A.playlist_tracks.count; i++)
		if (!strcmp(A.playlist_tracks.items[i].id, id))
			A.playlist_tracks.items[i].disliked = disliked;
}

static void sync_like_state(const YmTrack *track, int liked)
{
	liked_ids_set(track->id, liked);
	if (A.loaded && !strcmp(A.current.id, track->id))
		A.current.liked = liked;
	if (A.track_loading && !strcmp(A.pending_track.id, track->id))
		A.pending_track.liked = liked;
	for (int i = 0; i < A.list.count; i++)
		if (!strcmp(A.list.items[i].id, track->id))
			A.list.items[i].liked = liked;
	for (int i = 0; i < A.charts_cache.count; i++)
		if (!strcmp(A.charts_cache.items[i].id, track->id))
			A.charts_cache.items[i].liked = liked;
	for (int i = 0; i < A.play_queue.count; i++)
		if (!strcmp(A.play_queue.items[i].id, track->id))
			A.play_queue.items[i].liked = liked;
	for (int i = 0; i < A.artist.tracks.count; i++)
		if (!strcmp(A.artist.tracks.items[i].id, track->id))
			A.artist.tracks.items[i].liked = liked;
	for (int i = 0; i < A.album_tracks.count; i++)
		if (!strcmp(A.album_tracks.items[i].id, track->id))
			A.album_tracks.items[i].liked = liked;
	for (int i = 0; i < A.playlist_tracks.count; i++)
		if (!strcmp(A.playlist_tracks.items[i].id, track->id))
			A.playlist_tracks.items[i].liked = liked;

	int in_cache = -1;
	for (int i = 0; i < A.likes_cache.count; i++)
		if (!strcmp(A.likes_cache.items[i].id, track->id)) {
			in_cache = i;
			break;
		}
	if (liked && in_cache < 0 && A.liked_ids.valid) {
		const int keep = A.likes_cache.count < YM_MAX_TRACKS ? A.likes_cache.count : YM_MAX_TRACKS - 1;
		if (keep > 0)
			memmove(&A.likes_cache.items[1], &A.likes_cache.items[0], (size_t)keep * sizeof A.likes_cache.items[0]);
		A.likes_cache.items[0] = *track;
		A.likes_cache.items[0].liked = 1;
		A.likes_cache.count = keep + 1;
	} else if (!liked && in_cache >= 0) {
		memmove(&A.likes_cache.items[in_cache], &A.likes_cache.items[in_cache + 1],
			(size_t)(A.likes_cache.count - in_cache - 1) * sizeof A.likes_cache.items[0]);
		A.likes_cache.count--;
	}
}

static int liked_artists_has(const char *id)
{
	if (!id || !id[0])
		return 0;
	for (int i = 0; i < A.liked_artist_ids.count; i++)
		if (strcmp(A.liked_artist_ids.ids[i], id) == 0)
			return 1;
	for (int i = 0; i < A.liked_artists.count; i++)
		if (strcmp(A.liked_artists.items[i].id, id) == 0)
			return 1;
	return 0;
}

static const int *home_pl_order(void)
{
	static const int winter_ord[YM_PL_COUNT] = { YM_PL_NEWYEAR, YM_PL_PERSONAL, YM_PL_MINE, YM_PL_EDITORIAL };
	static const int default_ord[YM_PL_COUNT] = { YM_PL_PERSONAL, YM_PL_NEWYEAR, YM_PL_MINE, YM_PL_EDITORIAL };
	return A.cfg.winter ? winter_ord : default_ord;
}

static const YmPlaylistList *home_playlist_list(int *out_tab)
{
	const int *const order = home_pl_order();
	for (int i = 0; i < YM_PL_COUNT; i++) {
		const int t = order[i];
		if (A.pl_cache[t].count > 0) {
			if (out_tab)
				*out_tab = t;
			return &A.pl_cache[t];
		}
	}
	if (out_tab)
		*out_tab = order[0];
	return NULL;
}

static void clamp_home_pl_sel(void)
{
	const YmPlaylistList *const pl = home_playlist_list(NULL);
	const int cnt = pl ? pl->count : 0;
	if (cnt <= 0) {
		A.home_pl_sel = 0;
		A.home_pl_off = 0;
		if (A.home_sel == 4)
			A.home_sel = 1;
		return;
	}
	if (A.home_pl_sel < 0)
		A.home_pl_sel = 0;
	if (A.home_pl_sel >= cnt)
		A.home_pl_sel = cnt - 1;
	const int max_off = cnt > 3 ? cnt - 3 : 0;
	if (A.home_pl_off > max_off)
		A.home_pl_off = max_off;
	if (A.home_pl_sel < A.home_pl_off)
		A.home_pl_off = A.home_pl_sel;
	else if (A.home_pl_sel >= A.home_pl_off + 3)
		A.home_pl_off = A.home_pl_sel - 2;
	if (A.home_pl_off < 0)
		A.home_pl_off = 0;
}

static void clamp_home_artist_sel(void)
{
	const int cnt = A.liked_artists.count;
	if (cnt <= 0) {
		A.home_artist_sel = 0;
		A.home_artist_off = 0;
		if (A.home_sel == 5)
			A.home_sel = home_playlist_list(NULL) ? 4 : 1;
		return;
	}
	if (A.home_artist_sel < 0)
		A.home_artist_sel = 0;
	if (A.home_artist_sel >= cnt)
		A.home_artist_sel = cnt - 1;
	const int max_off = cnt > 3 ? cnt - 3 : 0;
	if (A.home_artist_off > max_off)
		A.home_artist_off = max_off;
	if (A.home_artist_sel < A.home_artist_off)
		A.home_artist_off = A.home_artist_sel;
	else if (A.home_artist_sel >= A.home_artist_off + 3)
		A.home_artist_off = A.home_artist_sel - 2;
	if (A.home_artist_off < 0)
		A.home_artist_off = 0;
}

static void sync_artist_like_state(const YmArtist *ar, int liked)
{
	if (!ar || !ar->id[0])
		return;
	int found_id = -1;
	for (int i = 0; i < A.liked_artist_ids.count; i++)
		if (strcmp(A.liked_artist_ids.ids[i], ar->id) == 0) {
			found_id = i;
			break;
		}
	if (liked && found_id < 0) {
		if (A.liked_artist_ids.count < YM_MAX_LIKED_IDS)
			snprintf(A.liked_artist_ids.ids[A.liked_artist_ids.count++], sizeof A.liked_artist_ids.ids[0], "%s",
				ar->id);
		A.liked_artist_ids.total++;
		A.liked_artists_total = A.liked_artist_ids.total;
	} else if (!liked && found_id >= 0) {
		memmove(&A.liked_artist_ids.ids[found_id], &A.liked_artist_ids.ids[found_id + 1],
			(size_t)(A.liked_artist_ids.count - found_id - 1) * sizeof A.liked_artist_ids.ids[0]);
		A.liked_artist_ids.count--;
		if (A.liked_artist_ids.total > 0)
			A.liked_artist_ids.total--;
		A.liked_artists_total = A.liked_artist_ids.total;
	}

	int in_cache = -1;
	for (int i = 0; i < A.liked_artists.count; i++)
		if (strcmp(A.liked_artists.items[i].id, ar->id) == 0) {
			in_cache = i;
			break;
		}
	if (liked) {
		if (in_cache < 0) {
			const int keep = A.liked_artists.count < YM_MAX_ARTISTS ? A.liked_artists.count : YM_MAX_ARTISTS - 1;
			if (keep > 0)
				memmove(&A.liked_artists.items[1], &A.liked_artists.items[0],
					(size_t)keep * sizeof A.liked_artists.items[0]);
			A.liked_artists.items[0] = *ar;
			A.liked_artists.count = keep + 1;
		} else {
			if (!A.liked_artists.items[in_cache].cover_uri[0] && ar->cover_uri[0])
				A.liked_artists.items[in_cache] = *ar;
		}
	} else if (in_cache >= 0) {
		memmove(&A.liked_artists.items[in_cache], &A.liked_artists.items[in_cache + 1],
			(size_t)(A.liked_artists.count - in_cache - 1) * sizeof A.liked_artists.items[0]);
		A.liked_artists.count--;
	}
	if (A.liked_artists_total < A.liked_artists.count)
		A.liked_artists_total = A.liked_artists.count;
	clamp_home_artist_sel();
}


static const char *screen_source_name(Screen s)
{
	if (s == SCR_WAVE)
		return "Моя волна";
	if (s == SCR_LIKES)
		return "Мне нравится";
	if (s == SCR_CHARTS)
		return "Чарты";
	if (s == SCR_PLAYLISTS)
		return "Плейлисты";
	if (s == SCR_SEARCH)
		return "Поиск";
	if (s == SCR_SETTINGS)
		return "Настройки";
	if (s == SCR_ARTIST)
		return A.artist.artist.name[0] ? A.artist.artist.name : (A.artist_want_name[0] ? A.artist_want_name : "Артист");
	if (s == SCR_ALBUM)
		return A.album_meta.title[0] ? A.album_meta.title : (A.album_want_title[0] ? A.album_want_title : "Альбом");
	if (s == SCR_PLAYLIST)
		return A.playlist_meta.title[0] ? A.playlist_meta.title
										: (A.pl_want_title[0] ? A.pl_want_title : "Плейлист");
	return "ym360";
}

static int queue_next_index(void)
{
	if (A.play_queue.count <= 0 || A.repeat_mode == 1)
		return -1;
	if (A.queue_index + 1 < A.play_queue.count)
		return A.queue_index + 1;
	if (A.repeat_mode == 2 && A.play_queue.count > 1)
		return 0;
	return -1;
}

static void wave_recent_save(void)
{
	FILE *const f = fopen("ymusic_history.txt", "wb");
	if (!f)
		return;
	for (int i = 0; i < A.wave_recent_count; i++)
		fprintf(f, "%s\n", A.wave_recent[i].key);
	fclose(f);
}

static int wave_recent_has_id(const char *id)
{
	if (!id || !id[0])
		return 0;
	for (int i = 0; i < A.wave_recent_count; i++)
		if (strcmp(A.wave_recent[i].id, id) == 0)
			return 1;
	return 0;
}

static void wave_recent_add(const char *id, const char *album_id, int persist)
{
	if (!id || !id[0])
		return;
	char key[48];
	if (album_id && album_id[0])
		snprintf(key, sizeof key, "%s:%s", id, album_id);
	else
		snprintf(key, sizeof key, "%s", id);

	int found = -1;
	for (int i = 0; i < A.wave_recent_count; i++) {
		if (strcmp(A.wave_recent[i].id, id) == 0) {
			found = i;
			break;
		}
	}
	if (found >= 0) {
		if (found + 1 < A.wave_recent_count)
			memmove(&A.wave_recent[found], &A.wave_recent[found + 1],
				(size_t)(A.wave_recent_count - found - 1) * sizeof A.wave_recent[0]);
		A.wave_recent_count--;
	} else if (A.wave_recent_count >= WAVE_RECENT_MAX) {
		memmove(&A.wave_recent[0], &A.wave_recent[1],
			(size_t)(WAVE_RECENT_MAX - 1) * sizeof A.wave_recent[0]);
		A.wave_recent_count = WAVE_RECENT_MAX - 1;
	}
	WaveRecent *const dst = &A.wave_recent[A.wave_recent_count++];
	snprintf(dst->id, sizeof dst->id, "%s", id);
	snprintf(dst->key, sizeof dst->key, "%s", key);
	if (persist)
		wave_recent_save();
}

static void wave_recent_load(void)
{
	A.wave_recent_count = 0;
	FILE *const f = fopen("ymusic_history.txt", "rb");
	if (!f)
		return;
	char line[64];
	while (fgets(line, (int)sizeof line, f)) {
		size_t n = strlen(line);
		while (n > 0 && (line[n - 1] == '\r' || line[n - 1] == '\n' || line[n - 1] == ' '))
			line[--n] = '\0';
		if (n == 0)
			continue;
		char *colon = strchr(line, ':');
		if (colon) {
			*colon = '\0';
			wave_recent_add(line, colon + 1, 0);
		} else {
			wave_recent_add(line, "", 0);
		}
	}
	fclose(f);
	xsdk_log_write("ym360: loaded %d recent track ids", A.wave_recent_count);
}

static int track_list_has_id(const YmTrackList *list, const char *id)
{
	if (!list || !id || !id[0])
		return 0;
	for (int i = 0; i < list->count; i++)
		if (strcmp(list->items[i].id, id) == 0)
			return 1;
	return 0;
}

static void wave_filter_into(const YmTrackList *in, YmTrackList *out, int skip_recent)
{
	out->count = 0;
	if (!in)
		return;
	for (int i = 0; i < in->count && out->count < YM_MAX_TRACKS; i++) {
		YmTrack t = in->items[i];
		if (!t.id[0])
			continue;
		if (disliked_ids_has(t.id))
			continue;
		if (track_list_has_id(out, t.id))
			continue;
		if (skip_recent && (wave_recent_has_id(t.id) || (A.loaded && strcmp(A.current.id, t.id) == 0)))
			continue;
		if (A.liked_ids.valid)
			t.liked = liked_ids_has(t.id);
		t.disliked = 0;
		out->items[out->count++] = t;
	}
}

// reason: 0 = skip/switch, 1 = finished naturally, 2 = disliked while playing.
static void report_track_end(int reason)
{
	if (!A.loaded || !A.current.id[0] || A.play_reported || !A.have_token)
		return;
	A.play_reported = 1;
	const int dur_ms = player_duration_ms() > 0 ? player_duration_ms() : A.current.duration_ms;
	const double dur_s = dur_ms > 0 ? (double)dur_ms / 1000.0 : 0.0;
	const double pos_s = (reason == 1 && dur_s > 0.0) ? dur_s : ((double)player_position_ms() / 1000.0);
	double played_s = A.play_accum_s;
	if (reason == 1 && dur_s > 0.0 && played_s < 1.0)
		played_s = dur_s;

	if (A.play_from_wave) {
		const YmWaveFbType ft =
			reason == 1 ? YM_WFB_TRACK_FINISHED : (reason == 2 ? YM_WFB_DISLIKE : YM_WFB_SKIP);
		fb_push_wave(A.play_wave_sid, A.play_wave_batch, ft, A.current.id, A.current.album_id, played_s);
	}
	if (reason == 1 || played_s >= 3.0) {
		const char *const from = A.play_from_wave ? "radio-mobile-user-onyourwave-default" : "ym360";
		fb_push_play_audio(&A.current, A.play_id, from, (int)(dur_s + 0.5), played_s, pos_s);
	}
}

static void begin_track_telemetry(const YmTrack *track, int persist_history)
{
	if (!track || !track->id[0])
		return;
	A.play_counter++;
	snprintf(A.play_id, sizeof A.play_id, "x360-%08x-%04u", (unsigned)(uint64_t)(A.now * 1000.0),
		(unsigned)(A.play_counter & 0xFFFFu));
	A.play_accum_s = 0.0;
	A.play_reported = 0;
	A.play_from_wave = (A.wave_mode && strcmp(A.current_source, "Моя волна") == 0) ? 1 : 0;
	if (A.play_from_wave) {
		snprintf(A.play_wave_sid, sizeof A.play_wave_sid, "%s", A.wave_ctx.use_session ? A.wave_ctx.session_id : "");
		snprintf(A.play_wave_batch, sizeof A.play_wave_batch, "%s",
			track->wave_batch_id[0] ? track->wave_batch_id : A.wave_ctx.batch_id);
		if (A.have_token)
			fb_push_wave(A.play_wave_sid, A.play_wave_batch, YM_WFB_TRACK_STARTED, track->id, track->album_id, 0.0);
	} else {
		A.play_wave_sid[0] = '\0';
		A.play_wave_batch[0] = '\0';
	}
	wave_recent_add(track->id, track->album_id, persist_history);
}

static int play_from_buffer(const YmTrack *track, uint8_t *mp3, size_t size, int preview, const char *source)
{
	if (!mp3) {
		A.track_loading = 0;
		set_error("Пустой ответ на трек");
		return -1;
	}
	ym_http_stream_cancel();
	if (A.loaded && !A.play_reported)
		report_track_end(0);
	A.current = *track;
	if (A.liked_ids.valid)
		A.current.liked = liked_ids_has(track->id);
	if (A.disliked_ids.valid)
		A.current.disliked = disliked_ids_has(track->id);
	A.current_preview = preview;
	if (source && source[0] && source != A.current_source)
		snprintf(A.current_source, sizeof A.current_source, "%s", source);
	const int played = player_play(mp3, size, A.current.duration_ms) == 0;
	check("mp3 decoded and queued to audio", played);
	if (!played) {
		A.track_loading = 0;
		set_error("Плеер: %s", player_error());
		return -1;
	}
	A.loaded = 1;
	A.track_loading = 0;
	A.auto_advancing = 0;
	A.auto_skip_count = 0;
	A.wave_advancing = 0;
	A.end_handled = 0;
	A.err_handled = 0;
	A.play_started_at = A.now;
	AN.buf_frac = 1.0f;
	begin_track_telemetry(&A.current, 1);
	if (preview)
		set_status("Без подписки играет превью");
	return 0;
}

static int play_from_stream(const YmTrack *track, YmStream *stream, int preview, const char *source)
{
	if (!stream) {
		A.track_loading = 0;
		set_error("Пустой аудиопоток");
		return -1;
	}
	if (A.loaded && !A.play_reported)
		report_track_end(0);
	A.current = *track;
	if (A.liked_ids.valid)
		A.current.liked = liked_ids_has(track->id);
	if (A.disliked_ids.valid)
		A.current.disliked = disliked_ids_has(track->id);
	A.current_preview = preview;
	if (source && source[0] && source != A.current_source)
		snprintf(A.current_source, sizeof A.current_source, "%s", source);
	const int played = player_play_stream(stream, A.current.duration_ms) == 0;
	check("mp3 decoded and queued to audio", played);
	if (!played) {
		ym_http_stream_cancel();
		A.track_loading = 0;
		set_error("Плеер: %s", player_error());
		return -1;
	}
	A.loaded = 1;
	A.track_loading = 0;
	A.auto_advancing = 0;
	A.auto_skip_count = 0;
	A.wave_advancing = 0;
	A.end_handled = 0;
	A.err_handled = 0;
	A.play_started_at = A.now;
	AN.buf_frac = player_buffered_frac();
	begin_track_telemetry(&A.current, 1);
	if (preview)
		set_status("Без подписки играет превью");
	return 0;
}

/* --------------------------------------------------------------- jobs */

static void start_ping(void)
{
	worker_lock();
	worker_submit_locked(JOB_PING);
	worker_unlock();
}

static void start_auth_code(void)
{
	if (worker_busy())
		return;
	worker_lock();
	worker_submit_locked(JOB_AUTH_CODE);
	worker_unlock();
	set_status("Запрашиваем код…");
}

static void start_auth_poll(void)
{
	worker_lock();
	snprintf(W.device_code, sizeof W.device_code, "%s", A.code.device_code);
	worker_submit_locked(JOB_AUTH_POLL);
	worker_unlock();
}

static void submit_search_now(void)
{
	worker_lock();
	snprintf(W.token, sizeof W.token, "%s", A.token);
	snprintf(W.query, sizeof W.query, "%s", A.query);
	worker_submit_locked(JOB_SEARCH);
	worker_unlock();
	xsdk_log_write("ym360: search query: '%s'", A.query);
}

static void defer_action(PendingKind kind)
{
	if (A.pending_act == PEND_TRACK && kind != PEND_TRACK) {
		A.track_loading = 0;
		A.auto_advancing = 0;
		A.pending_track_seq = ++A.track_req_seq;
	}
	if (A.pending_act == PEND_WAVE_NEXT && kind != PEND_WAVE_NEXT)
		A.wave_advancing = 0;
	A.pending_act = kind;
	worker_cancel_background();
	if (kind == PEND_TRACK)
		worker_cancel_track();
}

static void submit_search_artists_now(void)
{
	worker_lock();
	snprintf(W.token, sizeof W.token, "%s", A.token);
	snprintf(W.query, sizeof W.query, "%s", A.query);
	worker_submit_locked(JOB_SEARCH_ARTISTS);
	worker_unlock();
	xsdk_log_write("ym360: artist search query: '%s'", A.query);
}

static void submit_artist_now(const char *id)
{
	worker_lock();
	snprintf(W.token, sizeof W.token, "%s", A.token);
	snprintf(W.target_id, sizeof W.target_id, "%s", id);
	worker_submit_locked(JOB_ARTIST);
	worker_unlock();
	xsdk_log_write("ym360: fetch artist id='%s'", id);
}

static void submit_album_now(const char *id)
{
	worker_lock();
	snprintf(W.token, sizeof W.token, "%s", A.token);
	snprintf(W.target_id, sizeof W.target_id, "%s", id);
	worker_submit_locked(JOB_ALBUM);
	worker_unlock();
	xsdk_log_write("ym360: fetch album id='%s'", id);
}

static void submit_playlists_now(int tab)
{
	const int t = (tab >= 0 && tab < YM_PL_COUNT) ? tab : 0;
	worker_lock();
	snprintf(W.token, sizeof W.token, "%s", A.token);
	W.pl_cat = (YmPlaylistCategory)t;
	worker_submit_locked(JOB_PLAYLISTS);
	worker_unlock();
	xsdk_log_write("ym360: fetch playlists tab=%d", t);
}

static void submit_playlists_bg_now(int tab)
{
	const int t = (tab >= 0 && tab < YM_PL_COUNT) ? tab : 0;
	worker_lock();
	snprintf(W.token, sizeof W.token, "%s", A.token);
	W.pl_cat = (YmPlaylistCategory)t;
	worker_submit_locked(JOB_PLAYLISTS_BG);
	worker_unlock();
	xsdk_log_write("ym360: bg fetch playlists tab=%d", t);
}

static void submit_playlist_now(const YmPlaylist *pl)
{
	worker_lock();
	snprintf(W.token, sizeof W.token, "%s", A.token);
	snprintf(W.pl_uid, sizeof W.pl_uid, "%s", pl->uid);
	snprintf(W.pl_kind, sizeof W.pl_kind, "%s", pl->kind);
	snprintf(W.pl_uuid, sizeof W.pl_uuid, "%s", pl->uuid);
	W.pl_req = *pl;
	worker_submit_locked(JOB_PLAYLIST);
	worker_unlock();
	xsdk_log_write("ym360: fetch playlist key='%s'", pl->key);
}

static void submit_favorite_playlist_now(const YmPlaylist *pl, int liked)
{
	A.pending_fav_playlist = *pl;
	worker_lock();
	snprintf(W.token, sizeof W.token, "%s", A.token);
	W.pl_req = *pl;
	W.liked = liked;
	worker_submit_locked(JOB_FAVORITE_PLAYLIST);
	worker_unlock();
}

static void sync_playlist_like_state(const YmPlaylist *pl, int liked)
{
	if (!pl || !pl->key[0])
		return;
	for (int t = 0; t < YM_PL_COUNT; t++) {
		for (int i = 0; i < A.pl_cache[t].count; i++) {
			if (strcmp(A.pl_cache[t].items[i].key, pl->key) == 0)
				A.pl_cache[t].items[i].is_liked = liked;
		}
	}
	if (A.playlist_loaded && strcmp(A.playlist_meta.key, pl->key) == 0)
		A.playlist_meta.is_liked = liked;
	// Keep the "Мои" cache in sync when liking/unliking an external playlist.
	YmPlaylistList *const mine = &A.pl_cache[2];
	int idx = -1;
	for (int i = 0; i < mine->count; i++) {
		if (strcmp(mine->items[i].key, pl->key) == 0) {
			idx = i;
			break;
		}
	}
	if (liked && idx < 0 && A.pl_loaded[2]) {
		const int keep = mine->count < YM_MAX_PLAYLISTS ? mine->count : YM_MAX_PLAYLISTS - 1;
		if (keep > 0)
			memmove(&mine->items[1], &mine->items[0], (size_t)keep * sizeof mine->items[0]);
		mine->items[0] = *pl;
		mine->items[0].is_liked = 1;
		mine->count = keep + 1;
	} else if (!liked && idx >= 0 && !mine->items[idx].is_mine) {
		memmove(&mine->items[idx], &mine->items[idx + 1], (size_t)(mine->count - idx - 1) * sizeof mine->items[0]);
		mine->count--;
		if (A.pl_sel[2] >= mine->count)
			A.pl_sel[2] = mine->count > 0 ? mine->count - 1 : 0;
	}
}

static void start_search(void)
{
	if (!A.query[0]) {
		set_status("Нажмите X и введите запрос");
		return;
	}
	set_status("Ищем треки…");
	if (worker_busy()) {
		defer_action(PEND_SEARCH);
		return;
	}
	submit_search_now();
}

static void start_search_artists(void)
{
	if (!A.query[0]) {
		set_status("Нажмите X и введите запрос");
		return;
	}
	set_status("Ищем исполнителей…");
	if (worker_busy()) {
		defer_action(PEND_SEARCH_ARTISTS);
		return;
	}
	submit_search_artists_now();
}

static void start_search_current_tab(void)
{
	if (!A.query[0]) {
		A.list.count = 0;
		A.sel = 0;
		A.search_artists.count = 0;
		A.artist_sel = 0;
		return;
	}
	if (A.search_tab == 1)
		start_search_artists();
	else
		start_search();
}

static void set_search_tab(int tab)
{
	tab = tab ? 1 : 0;
	if (A.search_tab == tab)
		return;
	A.search_tab = tab;
	if (A.query[0]) {
		if (tab == 1 && strcmp(A.search_artists_q, A.query) != 0)
			start_search_artists();
		else if (tab == 0 && strcmp(A.search_tracks_q, A.query) != 0)
			start_search();
	}
}

static void start_artist(const char *id, const char *name_hint, int reset_data)
{
	if (!id || !id[0])
		return;
	char id_copy[24];
	char name_copy[128];
	snprintf(id_copy, sizeof id_copy, "%s", id);
	snprintf(name_copy, sizeof name_copy, "%s", name_hint ? name_hint : "");
	snprintf(A.artist_want_id, sizeof A.artist_want_id, "%s", id_copy);
	snprintf(A.artist_want_name, sizeof A.artist_want_name, "%s", name_copy);
	if (reset_data) {
		memset(&A.artist, 0, sizeof A.artist);
		A.artist_loaded = 0;
		A.artist_focus = 0;
		A.artist_alb_sel = 0;
		A.artist_trk_sel = 0;
	}
	set_status("Загружаем исполнителя…");
	A.cover_want[0] = '\0';
	A.cover_want_priority = 0;
	cover_retry_failed();
	if (worker_busy()) {
		snprintf(A.pending_act_id, sizeof A.pending_act_id, "%s", id_copy);
		defer_action(PEND_ARTIST);
		return;
	}
	submit_artist_now(id_copy);
}

static void start_album(const char *id, const char *title_hint, int reset_data)
{
	if (!id || !id[0])
		return;
	char id_copy[24];
	char title_copy[192];
	snprintf(id_copy, sizeof id_copy, "%s", id);
	snprintf(title_copy, sizeof title_copy, "%s", title_hint ? title_hint : "");
	snprintf(A.album_want_id, sizeof A.album_want_id, "%s", id_copy);
	snprintf(A.album_want_title, sizeof A.album_want_title, "%s", title_copy);
	if (reset_data) {
		memset(&A.album_meta, 0, sizeof A.album_meta);
		A.album_tracks.count = 0;
		A.album_loaded = 0;
		A.album_sel = 0;
	}
	set_status("Загружаем альбом…");
	A.cover_want[0] = '\0';
	A.cover_want_priority = 0;
	cover_retry_failed();
	if (worker_busy()) {
		snprintf(A.pending_act_id, sizeof A.pending_act_id, "%s", id_copy);
		defer_action(PEND_ALBUM);
		return;
	}
	submit_album_now(id_copy);
}

static void start_playlists(int tab, int reset_cache)
{
	const int t = (tab >= 0 && tab < YM_PL_COUNT) ? tab : 0;
	if (reset_cache) {
		A.pl_cache[t].count = 0;
		A.pl_loaded[t] = 0;
		A.pl_sel[t] = 0;
	}
	A.cover_want[0] = '\0';
	A.cover_want_priority = 0;
	cover_retry_failed();
	set_status(t == YM_PL_NEWYEAR ? "Загружаем новогодние плейлисты…" : "Загружаем плейлисты…");
	if (worker_busy()) {
		A.pending_act_pl_tab = t;
		defer_action(PEND_PLAYLISTS);
		return;
	}
	submit_playlists_now(t);
}

static void set_pl_tab(int tab)
{
	const int t = ((tab % YM_PL_COUNT) + YM_PL_COUNT) % YM_PL_COUNT;
	if (t == A.pl_tab)
		return;
	A.pl_tab = t;
	A.cover_want[0] = '\0';
	A.cover_want_priority = 0;
	cover_retry_failed();
	if (A.pl_sel[t] >= A.pl_cache[t].count)
		A.pl_sel[t] = 0;
	if (!A.pl_loaded[t])
		start_playlists(t, 0);
}

static void start_playlist(const YmPlaylist *pl, int reset_data)
{
	if (!pl || (!pl->key[0] && !pl->uuid[0]))
		return;
	YmPlaylist copy = *pl;
	if (!copy.key[0]) {
		if (copy.uid[0] && copy.kind[0])
			snprintf(copy.key, sizeof copy.key, "%s:%s", copy.uid, copy.kind);
		else
			snprintf(copy.key, sizeof copy.key, "%s", copy.uuid);
	}
	A.pl_want_meta = copy;
	snprintf(A.pl_want_key, sizeof A.pl_want_key, "%s", copy.key);
	snprintf(A.pl_want_title, sizeof A.pl_want_title, "%s", copy.title);
	if (reset_data) {
		A.playlist_meta = copy;
		A.playlist_tracks.count = 0;
		A.playlist_loaded = 0;
		A.playlist_sel = 0;
	}
	set_status("Загружаем плейлист…");
	A.cover_want[0] = '\0';
	A.cover_want_priority = 0;
	cover_retry_failed();
	if (worker_busy()) {
		A.pending_act_pl = copy;
		defer_action(PEND_PLAYLIST);
		return;
	}
	submit_playlist_now(&copy);
}

static void start_favorite_playlist(const YmPlaylist *pl, int liked)
{
	if (!A.have_token || !pl || !pl->uid[0] || !pl->kind[0])
		return;
	if (pl->is_mine) {
		set_status("Это ваш собственный плейлист");
		return;
	}
	set_status(liked ? "Сохраняем плейлист…" : "Убираем из избранного…");
	if (worker_busy()) {
		A.pending_act_pl = *pl;
		A.pending_act_liked = liked;
		defer_action(PEND_FAVORITE_PLAYLIST);
		return;
	}
	submit_favorite_playlist_now(pl, liked);
}

static void submit_charts_now(void)
{
	worker_lock();
	snprintf(W.token, sizeof W.token, "%s", A.token);
	worker_submit_locked(JOB_CHARTS);
	worker_unlock();
}

static void start_charts(void)
{
	set_status("Загружаем чарт…");
	if (worker_busy()) {
		defer_action(PEND_CHARTS);
		return;
	}
	submit_charts_now();
}

static void collect_wave_recent_locked(void)
{
	W.wave_recent_count = 0;
	// Copy up to WAVE_QUEUE_SEND_MAX oldest->newest keys from recent history + current wave queue.
	const int take_hist = A.wave_recent_count > 32 ? 32 : A.wave_recent_count;
	const int start = A.wave_recent_count - take_hist;
	for (int i = start; i < A.wave_recent_count && W.wave_recent_count < WAVE_QUEUE_SEND_MAX; i++)
		snprintf(W.wave_recent[W.wave_recent_count++], sizeof W.wave_recent[0], "%s", A.wave_recent[i].key);
	if (A.wave_mode) {
		for (int i = 0; i < A.play_queue.count && W.wave_recent_count < WAVE_QUEUE_SEND_MAX; i++) {
			const YmTrack *const t = &A.play_queue.items[i];
			if (!t->id[0])
				continue;
			char key[48];
			if (t->album_id[0])
				snprintf(key, sizeof key, "%s:%s", t->id, t->album_id);
			else
				snprintf(key, sizeof key, "%s", t->id);
			int dup = 0;
			for (int j = 0; j < W.wave_recent_count; j++) {
				if (strcmp(W.wave_recent[j], key) == 0) {
					dup = 1;
					break;
				}
			}
			if (!dup)
				snprintf(W.wave_recent[W.wave_recent_count++], sizeof W.wave_recent[0], "%s", key);
		}
	}
}

static void submit_wave_now(JobKind kind)
{
	worker_lock();
	snprintf(W.token, sizeof W.token, "%s", A.token);
	W.wave_fresh = (kind == JOB_WAVE) ? 1 : 0;
	W.wave_ctx = A.wave_ctx;
	collect_wave_recent_locked();
	worker_submit_locked(kind);
	worker_unlock();
}

static void start_wave(void)
{
	if (A.loaded && A.play_from_wave && !A.play_reported)
		report_track_end(0);
	A.wave_prefetch_retries = 0;
	set_status("Настраиваем Мою волну…");
	if (worker_busy()) {
		defer_action(PEND_WAVE);
		return;
	}
	submit_wave_now(JOB_WAVE);
}

static void start_wave_next(void)
{
	if (A.wave_advancing)
		return;
	if (A.loaded && A.play_from_wave && !A.play_reported)
		report_track_end(0);
	A.wave_advancing = 1;
	set_status("Подгружаем Мою волну…");
	if (worker_busy()) {
		defer_action(PEND_WAVE_NEXT);
		return;
	}
	submit_wave_now(JOB_WAVE_NEXT);
}

static void submit_likes_now(JobKind kind)
{
	worker_lock();
	snprintf(W.token, sizeof W.token, "%s", A.token);
	worker_submit_locked(kind);
	worker_unlock();
}

static void start_likes(void)
{
	if (!A.have_token)
		return;
	A.likes_bg_requested = 1;
	set_status("Загружаем любимое…");
	if (worker_busy()) {
		defer_action(PEND_LIKES);
		return;
	}
	submit_likes_now(JOB_LIKES);
}

static void submit_track_now(const YmTrack *track, uint32_t seq)
{
	worker_lock();
	snprintf(W.token, sizeof W.token, "%s", A.token);
	W.track = *track;
	W.job_seq = seq;
	worker_submit_locked(JOB_TRACK);
	worker_unlock();
}

static void start_track_impl(const YmTrack *track, const char *source, int is_auto, int is_new_req)
{
	const char *const src = (source && source[0]) ? source : "ym360";
	// Ignore duplicate click on the exact track that is already actively downloading.
	if (is_new_req && A.track_loading && track->id[0] && strcmp(A.pending_track.id, track->id) == 0 &&
		A.pending_act != PEND_TRACK && worker_active_kind() == JOB_TRACK &&
		worker_active_seq() == A.pending_track_seq) {
		return;
	}
	if (is_new_req) {
		A.pending_track_seq = ++A.track_req_seq;
		if (A.pending_act == PEND_TRACK)
			A.pending_act = PEND_NONE;
	}
	const uint32_t seq = A.pending_track_seq;

	// Instant restart from RAM if the same track is already loaded in the player.
	if (A.loaded && track->id[0] && strcmp(A.current.id, track->id) == 0 && player_state() != PLAYER_ERROR) {
		worker_cancel_track();
		report_track_end(0);
		player_seek_ms(0);
		player_resume();
		A.track_loading = 0;
		A.auto_advancing = 0;
		A.wave_advancing = 0;
		A.end_handled = 0;
		A.play_started_at = A.now;
		begin_track_telemetry(&A.current, 0);
		return;
	}
	A.pending_track = *track;
	A.track_loading = 1;
	A.auto_advancing = is_auto;
	if (is_new_req)
		ym_http_stream_cancel(); // stop downloading the previous track so the new one gets full bandwidth
	if (src != A.current_source)
		snprintf(A.current_source, sizeof A.current_source, "%s", src);
	if (worker_busy()) {
		A.pending_act_track = *track;
		A.pending_act_auto = is_auto;
		if (src != A.pending_act_source)
			snprintf(A.pending_act_source, sizeof A.pending_act_source, "%s", src);
		defer_action(PEND_TRACK);
		return;
	}
	submit_track_now(track, seq);
}

static void start_track_ex(const YmTrack *track, const char *source, int is_auto)
{
	start_track_impl(track, source, is_auto, 1);
}

static void start_from_track_list(const YmTrackList *list, int idx, const char *source, int wave_mode)
{
	if (!list || idx < 0 || idx >= list->count)
		return;
	A.play_queue = *list;
	A.queue_index = idx;
	A.wave_mode = wave_mode;
	A.auto_skip_count = 0;
	A.wave_advancing = 0;
	start_track_ex(&A.play_queue.items[idx], source, 0);
}

static void start_from_list(int idx)
{
	start_from_track_list(&A.list, idx, screen_source_name(A.screen), A.screen == SCR_WAVE);
}

static void submit_favorite_now(const YmTrack *track, int liked)
{
	A.pending_favorite = *track;
	worker_lock();
	snprintf(W.token, sizeof W.token, "%s", A.token);
	W.track = *track;
	W.liked = liked;
	worker_submit_locked(JOB_FAVORITE);
	worker_unlock();
}

static void start_favorite(const YmTrack *track, int liked)
{
	if (!A.have_token)
		return;
	set_status(liked ? "Сохраняем в любимое…" : "Убираем из любимого…");
	if (worker_busy()) {
		A.pending_act_track = *track;
		A.pending_act_liked = liked;
		defer_action(PEND_FAVORITE);
		return;
	}
	submit_favorite_now(track, liked);
}

static void submit_dislikes_bg_now(void)
{
	worker_lock();
	snprintf(W.token, sizeof W.token, "%s", A.token);
	worker_submit_locked(JOB_DISLIKES_BG);
	worker_unlock();
}

static void submit_feedback_now(void)
{
	worker_lock();
	snprintf(W.token, sizeof W.token, "%s", A.token);
	worker_submit_locked(JOB_FEEDBACK);
	worker_unlock();
}

static void submit_dislike_now(const YmTrack *track, int disliked)
{
	A.pending_dislike = *track;
	worker_lock();
	snprintf(W.token, sizeof W.token, "%s", A.token);
	W.track = *track;
	W.disliked = disliked;
	worker_submit_locked(JOB_DISLIKE);
	worker_unlock();
}

static void start_dislike(const YmTrack *track, int disliked)
{
	if (!A.have_token || !track || !track->id[0])
		return;
	A.pending_dislike_fb_sent = 0;
	if (disliked && A.loaded && strcmp(A.current.id, track->id) == 0 && !A.play_reported) {
		report_track_end(2);
		A.pending_dislike_fb_sent = 1;
	}
	set_status(disliked ? "Скрываем трек…" : "Убираем дизлайк…");
	if (worker_busy()) {
		A.pending_act_track = *track;
		A.pending_act_liked = disliked;
		defer_action(PEND_DISLIKE);
		return;
	}
	submit_dislike_now(track, disliked);
}

static void submit_likes_artists_bg_now(void)
{
	worker_lock();
	snprintf(W.token, sizeof W.token, "%s", A.token);
	worker_submit_locked(JOB_LIKES_ARTISTS_BG);
	worker_unlock();
}

static void submit_favorite_artist_now(const YmArtist *ar, int liked)
{
	A.pending_fav_artist = *ar;
	worker_lock();
	snprintf(W.token, sizeof W.token, "%s", A.token);
	W.artist_req = *ar;
	W.liked = liked;
	worker_submit_locked(JOB_FAVORITE_ARTIST);
	worker_unlock();
}

static void start_favorite_artist(const YmArtist *ar, int liked)
{
	if (!A.have_token || !ar || !ar->id[0])
		return;
	set_status(liked ? "Добавляем исполнителя…" : "Убираем исполнителя…");
	if (worker_busy()) {
		A.pending_act_artist = *ar;
		A.pending_act_liked = liked;
		defer_action(PEND_FAVORITE_ARTIST);
		return;
	}
	submit_favorite_artist_now(ar, liked);
}

static void toggle_current_artist_fav(void)
{
	YmArtist target;
	memset(&target, 0, sizeof target);
	if (A.artist_loaded && A.artist.artist.id[0] && strcmp(A.artist.artist.id, A.artist_want_id) == 0) {
		target = A.artist.artist;
	} else if (A.artist_want_id[0]) {
		snprintf(target.id, sizeof target.id, "%s", A.artist_want_id);
		snprintf(target.name, sizeof target.name, "%s",
			A.artist_want_name[0] ? A.artist_want_name : "Исполнитель");
	}
	if (!target.id[0])
		return;
	start_favorite_artist(&target, !liked_artists_has(target.id));
}

static void service_pending_action(void)
{
	if (A.pending_act == PEND_NONE || worker_busy())
		return;
	const PendingKind act = A.pending_act;
	A.pending_act = PEND_NONE;
	switch (act) {
	case PEND_SEARCH:
		if (A.query[0])
			submit_search_now();
		break;
	case PEND_SEARCH_ARTISTS:
		if (A.query[0])
			submit_search_artists_now();
		break;
	case PEND_ARTIST:
		if (A.pending_act_id[0])
			submit_artist_now(A.pending_act_id);
		break;
	case PEND_ALBUM:
		if (A.pending_act_id[0])
			submit_album_now(A.pending_act_id);
		break;
	case PEND_PLAYLISTS:
		submit_playlists_now(A.pending_act_pl_tab);
		break;
	case PEND_PLAYLIST:
		if (A.pending_act_pl.key[0] || A.pending_act_pl.uuid[0])
			submit_playlist_now(&A.pending_act_pl);
		break;
	case PEND_CHARTS:
		submit_charts_now();
		break;
	case PEND_WAVE:
		submit_wave_now(JOB_WAVE);
		break;
	case PEND_WAVE_NEXT:
		submit_wave_now(JOB_WAVE_NEXT);
		break;
	case PEND_LIKES:
		submit_likes_now(JOB_LIKES);
		break;
	case PEND_TRACK:
		start_track_impl(&A.pending_act_track, A.pending_act_source, A.pending_act_auto, 0);
		break;
	case PEND_FAVORITE:
		submit_favorite_now(&A.pending_act_track, A.pending_act_liked);
		break;
	case PEND_DISLIKE:
		submit_dislike_now(&A.pending_act_track, A.pending_act_liked);
		break;
	case PEND_FAVORITE_ARTIST:
		submit_favorite_artist_now(&A.pending_act_artist, A.pending_act_liked);
		break;
	case PEND_FAVORITE_PLAYLIST:
		submit_favorite_playlist_now(&A.pending_act_pl, A.pending_act_liked);
		break;
	default:
		break;
	}
}

static void advance_playback(int is_auto)
{
	if (A.repeat_mode == 1) {
		report_track_end(1);
		player_seek_ms(0);
		player_resume();
		A.end_handled = 0;
		A.play_started_at = A.now;
		begin_track_telemetry(&A.current, 0);
		return;
	}
	if (A.repeat_mode == 2 && A.play_queue.count == 1) {
		report_track_end(1);
		player_seek_ms(0);
		player_resume();
		A.end_handled = 0;
		A.play_started_at = A.now;
		begin_track_telemetry(&A.current, 0);
		return;
	}
	const int next = queue_next_index();
	if (next >= 0) {
		A.queue_index = next;
		start_track_ex(&A.play_queue.items[next], A.current_source, is_auto);
	} else if (A.wave_mode && A.play_queue.count > 0) {
		start_wave_next();
	}
}

// Manual track switch from the right analog stick (dir > 0 = next / stick down, dir < 0 = prev / stick up).
static void skip_track(int dir)
{
	if ((!A.loaded && !A.track_loading) || A.play_queue.count <= 0)
		return;
	A.auto_skip_count = 0;
	A.end_handled = 0;
	A.lyrics_manual_until = 0.0;
	if (dir > 0) {
		if (A.queue_index + 1 < A.play_queue.count) {
			report_track_end(0);
			A.queue_index++;
			A.wave_advancing = 0;
			start_track_ex(&A.play_queue.items[A.queue_index], A.current_source, 0);
		} else if (A.wave_mode) {
			report_track_end(0);
			start_wave_next();
		} else if (A.repeat_mode == 2 && A.play_queue.count > 1) {
			report_track_end(0);
			A.queue_index = 0;
			A.wave_advancing = 0;
			start_track_ex(&A.play_queue.items[0], A.current_source, 0);
		} else {
			set_status("Это последний трек");
		}
	} else {
		if (A.queue_index > 0) {
			report_track_end(0);
			A.queue_index--;
			A.wave_advancing = 0;
			start_track_ex(&A.play_queue.items[A.queue_index], A.current_source, 0);
		} else if (A.repeat_mode == 2 && A.play_queue.count > 1) {
			report_track_end(0);
			A.queue_index = A.play_queue.count - 1;
			A.wave_advancing = 0;
			start_track_ex(&A.play_queue.items[A.queue_index], A.current_source, 0);
		} else if (A.loaded && !A.track_loading && player_position_ms() > 1500) {
			report_track_end(0);
			player_seek_ms(0);
			A.play_started_at = A.now;
			begin_track_telemetry(&A.current, 0);
		} else {
			set_status("Это первый трек");
		}
	}
}

static void wave_queue_service(void)
{
	if (!A.loaded || !A.have_token || A.track_loading || A.pending_act != PEND_NONE || worker_busy())
		return;
	if (!A.wave_mode || A.repeat_mode != 0 || A.play_queue.count <= 0 || !A.current.id[0])
		return;
	if (queue_next_index() >= 0 || player_state() != PLAYER_PLAYING)
		return;
	const int dur_ms = player_duration_ms() > 0 ? player_duration_ms() : A.current.duration_ms;
	const int pos_ms = player_position_ms();
	if (strcmp(A.wave_prefetch_id, A.current.id) != 0 && (dur_ms <= 35000 || (dur_ms - pos_ms) <= 35000)) {
		// Last track of a My Wave batch: fetch the next batch of track IDs (not MP3 audio) near the end.
		snprintf(A.wave_prefetch_id, sizeof A.wave_prefetch_id, "%s", A.current.id);
		submit_wave_now(JOB_WAVE_PREFETCH);
	}
}

static void lyrics_close(void)
{
	if (!A.lyrics_open)
		return;
	A.lyrics_open = 0;
	A.lyrics_mode = 0;
	A.lyrics_manual_req = 0;
	A.lyrics_req_seq++;
	if (job_is_lyrics(worker_active_kind()))
		worker_cancel_background();
	if (A.lyrics_state == 1)
		A.lyrics_state = 0;
	if (A.lyrics_search_state == 1)
		A.lyrics_search_state = 0;
}

static void lyrics_open_search_kb(void)
{
	char init[400] = { 0 };
	if (A.lyrics_query[0] && strcmp(A.lyrics_query_track_id, A.current.id) == 0) {
		snprintf(init, sizeof init, "%s", A.lyrics_query);
	} else if (A.loaded && A.current.title[0]) {
		if (A.current.artist[0])
			snprintf(init, sizeof init, "%s %s", A.current.title, A.current.artist);
		else
			snprintf(init, sizeof init, "%s", A.current.title);
	}
	A.kb_purpose = KB_PURPOSE_LYRICS;
	kb_open_titled(init, "Поиск текста песни (LRCLIB)", A.now);
	if (A.cfg.kb_default == 1)
		kb_force_layout(KB_RU);
	else if (A.cfg.kb_default == 2)
		kb_force_layout(KB_EN);
}

static void lyrics_request_search(const char *query)
{
	snprintf(A.lyrics_query, sizeof A.lyrics_query, "%s", query ? query : "");
	snprintf(A.lyrics_query_track_id, sizeof A.lyrics_query_track_id, "%s", A.loaded ? A.current.id : "");
	if (!A.lyrics_query[0])
		return;
	A.lyrics_mode = 1;
	A.lyrics_search_state = 1;
	A.lyrics_search_err[0] = '\0';
	A.lyrics_hits.count = 0;
	A.lyrics_hit_sel = 0;
	A.lyrics_manual_req = 1;
	A.lyrics_req_seq++;
	if (job_is_lyrics(worker_active_kind()) || worker_active_kind() == JOB_COVER)
		worker_cancel_background();
}

static void lyrics_request_pick(int id)
{
	if (id <= 0)
		return;
	A.lyrics_mode = 0;
	A.lyrics_pick_id = id;
	A.lyrics_state = 1;
	A.lyrics_err[0] = '\0';
	A.lyrics_scroll_init = 0;
	A.lyrics_manual_until = 0.0;
	A.lyrics_manual_req = 2;
	A.lyrics_req_seq++;
	if (A.loaded)
		snprintf(A.lyrics_track_id, sizeof A.lyrics_track_id, "%s", A.current.id);
	if (job_is_lyrics(worker_active_kind()) || worker_active_kind() == JOB_COVER)
		worker_cancel_background();
}

static void lyrics_service(void)
{
	if (!A.lyrics_open || A.pending_act != PEND_NONE)
		return;

	// If the track changed while the lyrics overlay is open, reset state for the new track.
	if (A.loaded && !A.track_loading && strcmp(A.lyrics_track_id, A.current.id) != 0) {
		snprintf(A.lyrics_track_id, sizeof A.lyrics_track_id, "%s", A.current.id);
		A.lyrics_mode = 0;
		A.lyrics_manual_req = 0;
		A.lyrics_req_seq++;
		A.lyrics_state = 0;
		A.lyrics_err[0] = '\0';
		A.lyrics.line_count = 0;
		A.lyrics.synced = 0;
		A.lyrics.instrumental = 0;
		A.lyrics_gen++;
		A.lyrics_scroll_y = 0.0f;
		A.lyrics_max_scroll = 0.0f;
		A.lyrics_scroll_init = 0;
		A.lyrics_manual_until = 0.0;
		if (job_is_lyrics(worker_active_kind()))
			worker_cancel_background();
	}

	if (A.lyrics_manual_req == 1 && A.lyrics_query[0]) {
		if (worker_active_kind() == JOB_COVER)
			worker_cancel_background();
		worker_lock();
		if (W.state == W_IDLE) {
			snprintf(W.query, sizeof W.query, "%s", A.lyrics_query);
			W.job_seq = A.lyrics_req_seq;
			W.lyrics_rc = 0;
			worker_submit_locked(JOB_LYRICS_SEARCH);
			A.lyrics_manual_req = 0;
			A.lyrics_search_state = 1;
		}
		worker_unlock();
		return;
	}
	if (A.lyrics_manual_req == 2 && A.lyrics_pick_id > 0) {
		if (worker_active_kind() == JOB_COVER)
			worker_cancel_background();
		worker_lock();
		if (W.state == W_IDLE) {
			W.lyrics_pick_id = A.lyrics_pick_id;
			W.track = A.current;
			W.job_seq = A.lyrics_req_seq;
			W.lyrics_rc = 0;
			worker_submit_locked(JOB_LYRICS_PICK);
			A.lyrics_manual_req = 0;
			A.lyrics_state = 1;
		}
		worker_unlock();
		return;
	}

	if (!A.loaded || A.track_loading || A.lyrics_mode != 0 || A.lyrics_state != 0)
		return;
	if (worker_active_kind() == JOB_COVER)
		worker_cancel_background();
	worker_lock();
	if (W.state == W_IDLE) {
		snprintf(W.token, sizeof W.token, "%s", A.token);
		W.track = A.current;
		W.job_seq = ++A.lyrics_req_seq;
		W.lyrics_rc = 0;
		worker_submit_locked(JOB_LYRICS);
		A.lyrics_state = 1;
	}
	worker_unlock();
}

static void open_search_kb(void)
{
	A.kb_purpose = KB_PURPOSE_SEARCH;
	kb_open(A.query, A.now);
	if (A.cfg.kb_default == 1)
		kb_force_layout(KB_RU);
	else if (A.cfg.kb_default == 2)
		kb_force_layout(KB_EN);
}

static void cache_clear_action(void)
{
	if (worker_active_kind() == JOB_COVER || job_is_lyrics(worker_active_kind()))
		worker_cancel_background();
	xsdk_gpu_wait(xsdk_gpu_fence(), 1000);
	for (int i = 0; i < COVER_N; i++) {
		if (A.covers[i].state == COVER_READY)
			xsdk_texture_free(&A.covers[i].tex);
		memset(&A.covers[i], 0, sizeof A.covers[i]);
	}
	A.cover_want[0] = '\0';
	A.cover_want_priority = 0;
	A.lyrics_track_id[0] = '\0';
	A.lyrics_state = 0;
	A.lyrics_err[0] = '\0';
	A.lyrics.line_count = 0;
	A.lyrics.synced = 0;
	A.lyrics.instrumental = 0;
	A.lyrics_hits.count = 0;
	A.lyrics_query[0] = '\0';
	A.lyrics_query_track_id[0] = '\0';
	A.lyrics_req_seq++;
	A.lyrics_gen++;
	set_status("Кэш обложек и текстов очищен");
}

static void nav_push_current(void)
{
	if (A.screen == SCR_AUTH)
		return;
	if (A.hist_len >= NAV_HIST_MAX) {
		memmove(&A.hist[0], &A.hist[1], (size_t)(NAV_HIST_MAX - 1) * sizeof A.hist[0]);
		A.hist_len = NAV_HIST_MAX - 1;
	}
	NavEntry *const e = &A.hist[A.hist_len++];
	memset(e, 0, sizeof *e);
	e->screen = A.screen;
	e->sel = A.screen == SCR_ALBUM ? A.album_sel
		: (A.screen == SCR_PLAYLIST ? A.playlist_sel
									: (A.screen == SCR_PLAYLISTS ? A.pl_sel[A.pl_tab] : A.sel));
	e->search_tab = A.search_tab;
	e->pl_tab = A.pl_tab;
	e->artist_sel = A.artist_sel;
	e->artist_focus = A.artist_focus;
	e->artist_alb_sel = A.artist_alb_sel;
	e->artist_trk_sel = A.artist_trk_sel;
	if (A.screen == SCR_ARTIST) {
		snprintf(e->id, sizeof e->id, "%s", A.artist_want_id);
		snprintf(e->title, sizeof e->title, "%s", A.artist_want_name);
	} else if (A.screen == SCR_ALBUM) {
		snprintf(e->id, sizeof e->id, "%s", A.album_want_id);
		snprintf(e->title, sizeof e->title, "%s", A.album_want_title);
	} else if (A.screen == SCR_PLAYLIST) {
		snprintf(e->uid, sizeof e->uid, "%s", A.pl_want_meta.uid);
		snprintf(e->kind, sizeof e->kind, "%s", A.pl_want_meta.kind);
		snprintf(e->uuid, sizeof e->uuid, "%s", A.pl_want_meta.uuid);
		snprintf(e->title, sizeof e->title, "%s", A.pl_want_title);
	}
}

static void open_artist_page(const char *id, const char *name, int push_hist)
{
	if (!id || !id[0]) {
		set_status("Страница исполнителя недоступна");
		return;
	}
	if (A.screen == SCR_ARTIST && strcmp(A.artist_want_id, id) == 0) {
		A.artist_pick_open = 0;
		return;
	}
	if (push_hist)
		nav_push_current();
	lyrics_close();
	A.artist_pick_open = 0;
	A.nav_focus = 0;
	A.screen = SCR_ARTIST;
	cover_retry_failed();
	if (A.artist_loaded && strcmp(A.artist.artist.id, id) == 0) {
		snprintf(A.artist_want_id, sizeof A.artist_want_id, "%s", id);
		snprintf(A.artist_want_name, sizeof A.artist_want_name, "%s",
			A.artist.artist.name[0] ? A.artist.artist.name : (name ? name : ""));
		A.artist_focus = A.artist.album_count > 0 ? 0 : 1;
		A.artist_alb_sel = 0;
		A.artist_trk_sel = 0;
		return;
	}
	start_artist(id, name, 1);
}

static void open_album_page(const char *id, const char *title, int push_hist)
{
	if (!id || !id[0])
		return;
	if (A.screen == SCR_ALBUM && strcmp(A.album_want_id, id) == 0)
		return;
	if (push_hist)
		nav_push_current();
	lyrics_close();
	A.artist_pick_open = 0;
	A.nav_focus = 0;
	A.screen = SCR_ALBUM;
	cover_retry_failed();
	if (A.album_loaded && strcmp(A.album_meta.id, id) == 0) {
		snprintf(A.album_want_id, sizeof A.album_want_id, "%s", id);
		snprintf(A.album_want_title, sizeof A.album_want_title, "%s",
			A.album_meta.title[0] ? A.album_meta.title : (title ? title : ""));
		A.album_sel = 0;
		return;
	}
	start_album(id, title, 1);
}

static void open_playlist_page(const YmPlaylist *pl, int push_hist)
{
	if (!pl || (!pl->key[0] && !pl->uuid[0]))
		return;
	if (A.screen == SCR_PLAYLIST && strcmp(A.pl_want_key, pl->key) == 0)
		return;
	if (push_hist)
		nav_push_current();
	lyrics_close();
	A.artist_pick_open = 0;
	A.nav_focus = 0;
	A.screen = SCR_PLAYLIST;
	cover_retry_failed();
	if (A.playlist_loaded && strcmp(A.playlist_meta.key, pl->key) == 0) {
		A.pl_want_meta = A.playlist_meta;
		snprintf(A.pl_want_key, sizeof A.pl_want_key, "%s", pl->key);
		snprintf(A.pl_want_title, sizeof A.pl_want_title, "%s",
			A.playlist_meta.title[0] ? A.playlist_meta.title : pl->title);
		A.playlist_sel = 0;
		return;
	}
	start_playlist(pl, 1);
}

static void nav_pop_back(void)
{
	A.artist_pick_open = 0;
	A.nav_focus = 0;
	if (A.hist_len <= 0) {
		A.screen = SCR_HOME;
		return;
	}
	const NavEntry e = A.hist[--A.hist_len];
	A.screen = e.screen;
	if (e.screen == SCR_ARTIST) {
		if (A.artist_loaded && strcmp(A.artist.artist.id, e.id) == 0) {
			snprintf(A.artist_want_id, sizeof A.artist_want_id, "%s", e.id);
			snprintf(A.artist_want_name, sizeof A.artist_want_name, "%.*s",
				(int)(sizeof A.artist_want_name - 1),
				A.artist.artist.name[0] ? A.artist.artist.name : e.title);
			A.artist_focus = (e.artist_focus == 0 && A.artist.album_count > 0) ? 0 : 1;
			A.artist_alb_sel = e.artist_alb_sel < A.artist.album_count ? e.artist_alb_sel : 0;
			A.artist_trk_sel = e.artist_trk_sel < A.artist.tracks.count ? e.artist_trk_sel : 0;
		} else {
			start_artist(e.id, e.title, 1);
		}
	} else if (e.screen == SCR_ALBUM) {
		if (A.album_loaded && strcmp(A.album_meta.id, e.id) == 0) {
			snprintf(A.album_want_id, sizeof A.album_want_id, "%s", e.id);
			snprintf(A.album_want_title, sizeof A.album_want_title, "%s",
				A.album_meta.title[0] ? A.album_meta.title : e.title);
			A.album_sel = e.sel < A.album_tracks.count ? e.sel : 0;
		} else {
			start_album(e.id, e.title, 1);
		}
	} else if (e.screen == SCR_PLAYLIST) {
		char key[68];
		if (e.uid[0] && e.kind[0])
			snprintf(key, sizeof key, "%s:%s", e.uid, e.kind);
		else
			snprintf(key, sizeof key, "%s", e.uuid);
		if (A.playlist_loaded && strcmp(A.playlist_meta.key, key) == 0) {
			A.pl_want_meta = A.playlist_meta;
			snprintf(A.pl_want_key, sizeof A.pl_want_key, "%s", key);
			snprintf(A.pl_want_title, sizeof A.pl_want_title, "%.*s", (int)(sizeof A.pl_want_title - 1),
				A.playlist_meta.title[0] ? A.playlist_meta.title : e.title);
			A.playlist_sel = e.sel < A.playlist_tracks.count ? e.sel : 0;
		} else {
			YmPlaylist req = { 0 };
			snprintf(req.uid, sizeof req.uid, "%s", e.uid);
			snprintf(req.kind, sizeof req.kind, "%s", e.kind);
			snprintf(req.uuid, sizeof req.uuid, "%s", e.uuid);
			snprintf(req.key, sizeof req.key, "%s", key);
			snprintf(req.title, sizeof req.title, "%s", e.title);
			start_playlist(&req, 1);
		}
	} else if (e.screen == SCR_PLAYLISTS) {
		A.pl_tab = (e.pl_tab >= 0 && e.pl_tab < YM_PL_COUNT) ? e.pl_tab : 0;
		A.pl_tab_focus = 0;
		A.pl_sel[A.pl_tab] = e.sel < A.pl_cache[A.pl_tab].count ? e.sel : 0;
		if (!A.pl_loaded[A.pl_tab])
			start_playlists(A.pl_tab, 0);
	} else if (e.screen == SCR_SEARCH) {
		A.search_tab = e.search_tab;
		A.search_tab_focus = 0;
		A.sel = e.sel < A.list.count ? e.sel : 0;
		A.artist_sel = e.artist_sel < A.search_artists.count ? e.artist_sel : 0;
	} else if (e.screen == SCR_CHARTS) {
		if (A.list.count == 0 && A.charts_cache.count > 0)
			A.list = A.charts_cache;
		A.sel = e.sel < A.list.count ? e.sel : 0;
	} else if (e.screen == SCR_LIKES) {
		if (A.list.count == 0 && A.likes_cache.count > 0)
			A.list = A.likes_cache;
		A.sel = e.sel < A.list.count ? e.sel : 0;
	} else if (e.screen == SCR_WAVE) {
		A.sel = e.sel < A.list.count ? e.sel : 0;
	}
}

static const YmTrack *current_context_track(void)
{
	if (A.screen == SCR_ARTIST) {
		if (A.artist_focus == 1 && A.artist.tracks.count > 0 && A.artist_trk_sel < A.artist.tracks.count)
			return &A.artist.tracks.items[A.artist_trk_sel];
	} else if (A.screen == SCR_ALBUM) {
		if (A.album_tracks.count > 0 && A.album_sel < A.album_tracks.count)
			return &A.album_tracks.items[A.album_sel];
	} else if (A.screen == SCR_PLAYLIST) {
		if (A.playlist_tracks.count > 0 && A.playlist_sel < A.playlist_tracks.count)
			return &A.playlist_tracks.items[A.playlist_sel];
	} else if (A.screen == SCR_CHARTS || A.screen == SCR_WAVE || A.screen == SCR_LIKES ||
		(A.screen == SCR_SEARCH && A.search_tab == 0 && !A.search_tab_focus)) {
		if (A.list.count > 0 && A.sel < A.list.count)
			return &A.list.items[A.sel];
	}
	if (A.track_loading && A.pending_track.artist_count > 0)
		return &A.pending_track;
	if (A.loaded)
		return &A.current;
	if (A.track_loading)
		return &A.pending_track;
	return NULL;
}

static void open_artist_from_track(const YmTrack *t)
{
	if (!t) {
		set_status("Сначала выберите или включите трек");
		return;
	}
	if (t->artist_count <= 0) {
		set_status("Страница исполнителя недоступна");
		return;
	}
	if (t->artist_count == 1) {
		open_artist_page(t->artists[0].id, t->artists[0].name, 1);
		return;
	}
	A.artist_pick_count = t->artist_count < YM_MAX_TRACK_ARTISTS ? t->artist_count : YM_MAX_TRACK_ARTISTS;
	for (int i = 0; i < A.artist_pick_count; i++)
		A.artist_pick_items[i] = t->artists[i];
	A.artist_pick_sel = 0;
	A.artist_pick_open = 1;
}

static void open_screen(Screen s)
{
	const Screen prev = A.screen;
	lyrics_close();
	A.artist_pick_open = 0;
	A.nav_focus = 0;
	A.hist_len = 0;
	A.screen = s;
	if (s == prev)
		return;
	if (s == SCR_PLAYLISTS) {
		A.pl_tab_focus = 0;
		const int t = (A.pl_tab >= 0 && A.pl_tab < YM_PL_COUNT) ? A.pl_tab : 0;
		if (A.pl_sel[t] >= A.pl_cache[t].count)
			A.pl_sel[t] = 0;
		if (!A.pl_loaded[t])
			start_playlists(t, 0);
	} else if (s == SCR_CHARTS) {
		if (A.charts_cache.count > 0)
			A.list = A.charts_cache;
		else
			A.list.count = 0;
		A.sel = 0;
		start_charts();
	} else if (s == SCR_LIKES) {
		if (A.likes_cache.count > 0)
			A.list = A.likes_cache;
		else
			A.list.count = 0;
		A.sel = 0;
		start_likes();
	} else if (s == SCR_WAVE) {
		if (A.wave_mode && A.play_queue.count > 0) {
			A.list = A.play_queue;
			A.sel = (A.queue_index >= 0 && A.queue_index < A.list.count) ? A.queue_index : 0;
		} else {
			A.list.count = 0;
			A.sel = 0;
			start_wave();
		}
	} else if (s == SCR_SEARCH) {
		A.search_tab_focus = 0;
		A.list.count = 0;
		A.search_tracks_q[0] = '\0';
		A.sel = 0;
		A.artist_sel = 0;
		if (A.query[0])
			start_search_current_tab();
	} else if (s == SCR_SETTINGS) {
		A.settings_sel = 0;
	}
}

/* ----------------------------------------------------- drawing helpers */

static float text_cy(UiFontId font, float box_y, float box_h)
{
	return box_y + (box_h - ui_font_line_height(font)) * 0.5f;
}

static void text_centered_in(UiFontId font, float left, float width, float y, uint32_t argb, const char *s)
{
	float tw = 0.0f;
	ui_font_measure(font, s, &tw, NULL);
	ui_font_draw(font, left + (width - tw) * 0.5f, y, argb, s);
}

static void enter_sidebar(void)
{
	const Screen base = (A.screen == SCR_ARTIST || A.screen == SCR_ALBUM || A.screen == SCR_PLAYLIST)
		? (A.hist_len > 0 ? A.hist[0].screen : SCR_HOME)
		: A.screen;
	int idx = 1; // SCR_HOME fallback
	for (int i = 0; i < NAV_COUNT; i++)
		if (NAV_ORDER[i] == base)
			idx = i;
	A.nav_sel = idx;
	A.nav_focus = 1;
}

static void text_right_at(UiFontId font, float right_x, float y, uint32_t argb, const char *s)
{
	float tw = 0.0f;
	ui_font_measure(font, s, &tw, NULL);
	ui_font_draw(font, right_x - tw, y, argb, s);
}

// Draws a track title clipped with ellipsis, appending a compact rounded "E" badge when marked explicit (18+).
static void draw_track_title(UiFontId font, float x, float y, float max_w, uint32_t argb, const char *title,
	int is_explicit)
{
	if (!title)
		title = "";
	if (!is_explicit) {
		ui_font_draw_ellipsis(font, x, y, max_w, argb, title);
		return;
	}
	const float sz = font == UI_FONT_LG ? 18.0f : (font == UI_FONT_MD ? 15.0f : 14.0f);
	const float rad = font == UI_FONT_LG ? 4.0f : 3.5f;
	const float gap = font == UI_FONT_LG ? 7.0f : 6.0f;
	const float avail = max_w - gap - sz;
	if (avail <= 16.0f) {
		ui_font_draw_ellipsis(font, x, y, max_w, argb, title);
		return;
	}
	const float drawn = ui_font_draw_ellipsis_w(font, x, y, avail, argb, title);
	const float bx = x + drawn + gap;
	const float lh = ui_font_line_height(font);
	const float by = y + (lh - sz) * 0.5f;
	const uint32_t alpha = (argb >> 24) & 0xFFu;
	ui_quad(bx, by, sz, sz, rad, 0.0f, ui_with_alpha(0x00FFFFFFu, (0x2Au * alpha) / 255u));
	ui_rect_stroke(bx, by, sz, sz, rad, 1.0f, ui_with_alpha(0x00FFFFFFu, (0x38u * alpha) / 255u));
	text_centered_in(UI_FONT_XS, bx, sz, text_cy(UI_FONT_XS, by, sz),
		ui_with_alpha(0x00DCDCE4u, (0xE8u * alpha) / 255u), "E");
}

static void format_ms(int ms, char *out, size_t cap)
{
	if (ms < 0)
		ms = 0;
	const int total = ms / 1000;
	if (total >= 3600)
		snprintf(out, cap, "%d:%02d:%02d", total / 3600, (total / 60) % 60, total % 60);
	else
		snprintf(out, cap, "%d:%02d", total / 60, total % 60);
}

static const char *ru_tracks_word(int n)
{
	const int mod100 = n % 100;
	const int mod10 = n % 10;
	if (mod100 >= 11 && mod100 <= 14)
		return "треков";
	if (mod10 == 1)
		return "трек";
	if (mod10 >= 2 && mod10 <= 4)
		return "трека";
	return "треков";
}

static const char *ru_albums_word(int n)
{
	const int mod100 = n % 100;
	const int mod10 = n % 10;
	if (mod100 >= 11 && mod100 <= 14)
		return "альбомов";
	if (mod10 == 1)
		return "альбом";
	if (mod10 >= 2 && mod10 <= 4)
		return "альбома";
	return "альбомов";
}

static const char *ru_playlists_word(int n)
{
	const int mod100 = n % 100;
	const int mod10 = n % 10;
	if (mod100 >= 11 && mod100 <= 14)
		return "плейлистов";
	if (mod10 == 1)
		return "плейлист";
	if (mod10 >= 2 && mod10 <= 4)
		return "плейлиста";
	return "плейлистов";
}

static const char *ru_artists_word(int n)
{
	const int mod100 = n % 100;
	const int mod10 = n % 10;
	if (mod100 >= 11 && mod100 <= 14)
		return "исполнителей";
	if (mod10 == 1)
		return "исполнитель";
	if (mod10 >= 2 && mod10 <= 4)
		return "исполнителя";
	return "исполнителей";
}

static void format_listeners(int n, char *out, size_t cap)
{
	if (n >= 1000000)
		snprintf(out, cap, "%.1f млн слушателей", (double)n / 1000000.0);
	else if (n >= 1000)
		snprintf(out, cap, "%d тыс. слушателей", n / 1000);
	else
		snprintf(out, cap, "%d слушателей", n);
}

static const char *album_type_label(const char *type, int caps)
{
	if (type && strcmp(type, "single") == 0)
		return caps ? "СИНГЛ" : "Сингл";
	if (type && strcmp(type, "compilation") == 0)
		return caps ? "СБОРНИК" : "Сборник";
	if (type && strcmp(type, "podcast") == 0)
		return caps ? "ПОДКАСТ" : "Подкаст";
	return caps ? "АЛЬБОМ" : "Альбом";
}

// Minimalist circular artist avatar placeholder built from ui_quad (no extra icon glyph required).
static void draw_avatar_placeholder(float x, float y, float size)
{
	const float r = size * 0.5f;
	ui_grad_v(x, y, size, size, r, A.cfg.winter ? 0xFF1A2B45u : 0xFF282830u,
		A.cfg.winter ? 0xFF101B2Eu : 0xFF1A1A20u);
	ui_rect_stroke(x, y, size, size, r, 1.0f, A.cfg.winter ? 0x30BAE6FDu : 0x1EFFFFFFu);
	const uint32_t fg = A.cfg.winter ? 0xFF7CA4C8u : 0xFF6B6B76u;
	const float head = size * 0.28f;
	ui_quad(x + r - head * 0.5f, y + size * 0.24f, head, head, head * 0.5f, 0.0f, fg);
	const float sh_w = size * 0.50f;
	const float sh_h = size * 0.23f;
	ui_quad(x + r - sh_w * 0.5f, y + size * 0.57f, sh_w, sh_h, sh_h * 0.5f, 0.0f, fg);
}

static const char *animated_dots(void)
{
	const uint32_t p = (frame_no / 24u) % 3u;
	return p == 0 ? "." : p == 1 ? ".." : "...";
}

// Measures or draws a sleek compact Xbox button keycap badge + label; tinted=1 uses translucent frosted glass.
static float draw_hint_item_ex(float x, float cy, const char *key, const char *label, int tinted, int draw)
{
	float kw = 0.0f;
	float lw = 0.0f;
	ui_font_measure(UI_FONT_XS, key, &kw, NULL);
	ui_font_measure(UI_FONT_XS, label, &lw, NULL);
	const float pill_w = kw + 12.0f < 22.0f ? 22.0f : kw + 12.0f;
	const float pill_h = 20.0f;
	const float py = cy - pill_h * 0.5f;
	if (draw) {
		ui_quad(x, py, pill_w, pill_h, 6.0f, 0.0f, tinted ? 0x2E000000 : 0xFF232328);
		ui_rect_stroke(x, py, pill_w, pill_h, 6.0f, 1.0f, tinted ? 0x2CFFFFFF : 0x22FFFFFF);
		ui_font_draw(UI_FONT_XS, x + (pill_w - kw) * 0.5f, text_cy(UI_FONT_XS, py, pill_h) - 0.5f,
			tinted ? 0xE8FFFFFF : 0xFFD2D2DA, key);
		ui_font_draw(UI_FONT_XS, x + pill_w + 6.0f, text_cy(UI_FONT_XS, py, pill_h) - 0.5f,
			tinted ? 0xB8FFFFFF : UIM_TEXT_DIM, label);
	}
	return pill_w + 6.0f + lw;
}

static float draw_hint_item(float x, float cy, const char *key, const char *label, int draw)
{
	return draw_hint_item_ex(x, cy, key, label, 0, draw);
}

// Draws a rounded circular/pill button glyph inside a colored or glass pill button; returns badge width.
static float draw_inline_cap(float x, float cy, const char *key, int dark_on_light)
{
	float kw = 0.0f;
	ui_font_measure(UI_FONT_XS, key, &kw, NULL);
	const float h = 20.0f;
	const float w = kw + 10.0f < 20.0f ? 20.0f : kw + 10.0f;
	const float y = cy - h * 0.5f;
	ui_quad(x, y, w, h, h * 0.5f, 0.0f, dark_on_light ? 0x24000000 : 0x22FFFFFF);
	ui_font_draw(UI_FONT_XS, x + (w - kw) * 0.5f, text_cy(UI_FONT_XS, y, h) - 0.5f,
		dark_on_light ? UIM_TEXT_DARK : UIM_TEXT, key);
	return w;
}

typedef struct {
	const char *key;
	const char *label;
} HintPair;

static void draw_hint_row(float left, float width, float cy, const HintPair *items, int count)
{
	const float gap = 18.0f;
	float total = 0.0f;
	for (int i = 0; i < count; i++) {
		if (i > 0)
			total += gap;
		total += draw_hint_item(0.0f, cy, items[i].key, items[i].label, 0);
	}
	float x = left + (width - total) * 0.5f;
	for (int i = 0; i < count; i++) {
		x += draw_hint_item(x, cy, items[i].key, items[i].label, 1) + gap;
	}
}

// Draws the animated multi-layered Yandex Music "Моя волна" luminous starburst aurora.
static void draw_wave_aura(float cx, float cy, float scale, int active)
{
	const float t = (float)fmod((double)frame_no / 60.0, 6283.185);
	const float speed = active ? 1.45f : 0.80f;
	const float pulse = 1.0f + (active ? 0.055f : 0.028f) * sinf(t * (active ? 2.4f : 1.3f));
	const float pulse2 = 1.0f + 0.04f * cosf(t * 1.7f + 0.9f);
	const float s = scale * pulse;
	const float boost = active ? 1.0f : 0.90f;
	const float drift_x = 10.0f * sinf(t * 0.55f) * scale;
	const float drift_y = 6.0f * cosf(t * 0.43f) * scale;

	// Wide soft ambient violet-crimson halo anchoring the burst into the dark stage.
	ui_glow(cx + drift_x * 0.4f, cy - 8.0f * scale, 295.0f * s, 235.0f * s,
		ui_argb((uint32_t)(0x48 * boost), 0xB8, 0x12, 0x72), 1);
	ui_glow(cx - 38.0f * scale, cy + 16.0f * scale, 215.0f * s, 178.0f * s,
		ui_argb((uint32_t)(0x3E * boost), 0xFF, 0x42, 0x10), 1);

	// Sweeping outer magenta-pink asymmetric starburst flares.
	ui_wave_layer(0u, cx + drift_x, cy + drift_y, 430.0f * s * pulse2, 385.0f * s,
		t * 0.14f * speed - 0.25f, ui_argb((uint32_t)(0xD6 * boost), 0xF0, 0x18, 0x78), 1);
	// Counter-rotating vivid coral-orange mid flares.
	ui_wave_layer(1u, cx - drift_x * 0.6f, cy - drift_y * 0.5f, 380.0f * s, 340.0f * s * pulse2,
		-t * 0.18f * speed + 0.60f, ui_argb((uint32_t)(0xE0 * boost), 0xFF, 0x56, 0x0C), 1);
	// Radiant Yandex Yellow inner asymmetric star core (kept luminous, no muddy brown overlay).
	ui_wave_layer(2u, cx + 8.0f * scale, cy + 2.0f * scale, 295.0f * s, 272.0f * s,
		t * 0.11f * speed + 0.15f, ui_argb((uint32_t)(0xEC * boost), 0xFF, 0xE2, 0x1F), 0);
	// Warm bright solar glow radiating cleanly from the heart.
	ui_glow(cx, cy, 128.0f * s, 108.0f * s, ui_argb((uint32_t)(0x88 * boost), 0xFF, 0xD4, 0x00), 1);
}

static void draw_cover_placeholder(float x, float y, float size, float radius)
{
	ui_grad_4(x, y, size, size, radius, 0xFF28282E, 0xFF222227, 0xFF1A1A1F, 0xFF202025);
	const float isz = size * 0.44f;
	ui_icon(UI_ICON_NOTE, x + (size - isz) * 0.5f, y + (size - isz) * 0.5f, isz, 0xFF565660);
}

static uint32_t cover_tint(const XsdkTexture *tex)
{
	if (!tex || !A.cfg.animations)
		return 0xFFFFFFFFu;
	for (int i = 0; i < COVER_N; i++) {
		if (&A.covers[i].tex == tex) {
			const double age = A.now - A.covers[i].ready_at;
			if (age >= 0.22)
				return 0xFFFFFFFFu;
			const float t = anim_ease_out((float)(age > 0.0 ? age / 0.22 : 0.0));
			return ui_with_alpha(0x00FFFFFFu, (uint32_t)(t * 255.0f));
		}
	}
	return 0xFFFFFFFFu;
}

static void draw_cover_art(float x, float y, float size, float radius, const XsdkTexture *tex, uint32_t border_col)
{
	const uint32_t tint = cover_tint(tex);
	if (!tex || tint != 0xFFFFFFFFu)
		draw_cover_placeholder(x, y, size, radius);
	if (tex)
		ui_image_round(x, y, size, size, radius, tex, tint);
	if (border_col)
		ui_rect_stroke(x, y, size, size, radius, 1.0f, border_col);
}

static void draw_avatar_art(float x, float y, float size, const XsdkTexture *tex, float stroke_w, uint32_t stroke_col)
{
	const uint32_t tint = cover_tint(tex);
	if (!tex || tint != 0xFFFFFFFFu)
		draw_avatar_placeholder(x, y, size);
	if (tex) {
		ui_image_round(x, y, size, size, size * 0.5f, tex, tint);
		if (stroke_col && stroke_w > 0.0f)
			ui_rect_stroke(x, y, size, size, size * 0.5f, stroke_w, stroke_col);
	}
}

// Mini animated 3-bar equalizer for the currently playing track row.
static void draw_mini_eq(float cx, float cy, int playing)
{
	const float t = (float)frame_no * 0.16f;
	const float max_h = 14.0f;
	const float bw = 3.0f;
	const float gap = 2.0f;
	const float start_x = cx - (bw * 3.0f + gap * 2.0f) * 0.5f;
	const float base_y = cy + max_h * 0.5f;
	const float phases[3] = { 0.0f, 1.9f, 3.6f };
	for (int i = 0; i < 3; i++) {
		const float frac = playing ? (0.30f + 0.70f * fabsf(sinf(t + phases[i]))) : (i == 1 ? 0.55f : 0.30f);
		const float bh = max_h * frac;
		ui_quad(start_x + (float)i * (bw + gap), base_y - bh, bw, bh, 1.5f, 0.0f, UIM_AMBER);
	}
}

/* ------------------------------------------------------ shared chrome */

static uint32_t panel_bg_top(void)
{
	return A.cfg.winter ? 0xFF0E182Bu : UIM_PANEL_TOP;
}

static uint32_t panel_bg_bot(void)
{
	return A.cfg.winter ? 0xFF0A111Fu : UIM_PANEL;
}

static uint32_t panel_border_col(void)
{
	return A.cfg.winter ? 0x3CBAE6FDu : UIM_BORDER;
}

static float winter_hash(uint32_t x)
{
	x ^= x >> 16;
	x *= 0x7FEB352Du;
	x ^= x >> 15;
	x *= 0x846CA68Bu;
	x ^= x >> 16;
	return (float)(x & 0x00FFFFFFu) / (float)0x01000000u;
}

static float winter_time(void)
{
	return (float)fmod((double)frame_no / 60.0, 6283.185);
}

// Crisp 3-slider vector settings icon (no extra atlas glyph required).
static void draw_settings_icon(float x, float y, float size, uint32_t col)
{
	const float pad = size * 0.12f;
	const float w = size - pad * 2.0f;
	const float track_h = 2.0f;
	const float knob = 5.4f;
	const float frac[3] = { 0.24f, 0.72f, 0.40f };
	for (int i = 0; i < 3; i++) {
		const float cy = y + size * (0.24f + (float)i * 0.26f);
		ui_quad(x + pad, cy - track_h * 0.5f, w, track_h, 1.0f, 0.0f, col);
		const float kx = x + pad + w * frac[i] - knob * 0.5f;
		ui_quad(kx, cy - knob * 0.5f, knob, knob, knob * 0.5f, 0.0f, col);
	}
}

// Crisp circle-minus vector badge for disliked ("Не рекомендовать") tracks (no extra atlas glyph needed).
static void draw_dislike_mark(float cx, float cy, float r, uint32_t col)
{
	ui_rect_stroke(cx - r, cy - r, r * 2.0f, r * 2.0f, r, 1.6f, col);
	const float bw = r * 1.15f;
	ui_quad(cx - bw * 0.5f, cy - 0.9f, bw, 1.8f, 0.9f, 0.0f, col);
}

// Crisp little snowflake crystal built from rounded perpendicular + diamond bars.
static void draw_snowflake_mark(float cx, float cy, float r, uint32_t col)
{
	const float t = r * 0.24f < 1.5f ? 1.5f : r * 0.24f;
	ui_quad(cx - r, cy - t * 0.5f, r * 2.0f, t, t * 0.5f, 0.0f, col);
	ui_quad(cx - t * 0.5f, cy - r, t, r * 2.0f, t * 0.5f, 0.0f, col);
	const float d = r * 0.56f;
	const float dot = t * 1.15f;
	ui_quad(cx - d - dot * 0.5f, cy - d - dot * 0.5f, dot, dot, dot * 0.5f, 0.0f, col);
	ui_quad(cx + d - dot * 0.5f, cy - d - dot * 0.5f, dot, dot, dot * 0.5f, 0.0f, col);
	ui_quad(cx - d - dot * 0.5f, cy + d - dot * 0.5f, dot, dot, dot * 0.5f, 0.0f, col);
	ui_quad(cx + d - dot * 0.5f, cy + d - dot * 0.5f, dot, dot, dot * 0.5f, 0.0f, col);
}

static int winter_flake_count(int layer)
{
	static const int tbl[3][3] = {
		{ 30, 26, 12 }, // light: shell, panel, fg
		{ 54, 46, 22 }, // medium
		{ 92, 78, 36 }, // blizzard
	};
	const int lvl = (A.cfg.snow_level >= 0 && A.cfg.snow_level <= 2) ? A.cfg.snow_level : 1;
	return tbl[lvl][layer];
}

static void draw_winter_snow_layer(float x, float y, float w, float h, int count, float alpha_scale, float size_scale,
	float speed_scale, uint32_t seed_off, int with_glints)
{
	if (!A.cfg.winter || count <= 0 || w <= 2.0f || h <= 2.0f)
		return;
	const float t = winter_time();
	const float st = AN.snow_sway_t;
	const double py_phase = AN.snow_phase_y;
	const double px_phase = AN.snow_phase_x;
	const float cur_storm = AN.snow_init ? AN.snow_storm : 1.0f;
	const float cur_wind = AN.snow_init ? AN.snow_wind : 20.0f;
	// 0..1 blizzard blend for subtle wind gusts & motion-trail dots on fast flakes.
	float bliz = (cur_storm - 1.6f) / 2.2f;
	if (bliz < 0.0f)
		bliz = 0.0f;
	else if (bliz > 1.0f)
		bliz = 1.0f;
	const float margin = 20.0f;
	const double span_x = (double)w + (double)(margin * 2.0f);
	const double span_y = (double)h + (double)(margin * 2.0f);

	ui_clip_push((int32_t)x, (int32_t)y, (int32_t)w, (int32_t)h);
	for (int i = 0; i < count; i++) {
		const uint32_t s = seed_off + (uint32_t)i * 7919u;
		const float r0 = winter_hash(s + 1u);
		const float r1 = winter_hash(s + 2u);
		const float depth = 0.28f + 0.72f * winter_hash(s + 3u);
		const float r3 = winter_hash(s + 4u);

		const float vy_base = (22.0f + 50.0f * depth) * speed_scale;
		const float vx_base = (0.45f + 0.85f * depth) * speed_scale;
		const float sway = sinf(st * (0.55f + 0.90f * depth) + r3 * 6.283f) * (10.0f + 16.0f * depth);
		const float gust = bliz > 0.01f ? (sinf(st * 0.52f + r1 * 4.2f) * 26.0f * depth * bliz) : 0.0f;
		double fx_d = fmod((double)r0 * span_x + px_phase * (double)vx_base + (double)(sway + gust), span_x);
		if (fx_d < 0.0)
			fx_d += span_x;
		double fy_d = fmod((double)r1 * span_y + py_phase * (double)vy_base, span_y);
		if (fy_d < 0.0)
			fy_d += span_y;
		const float px = x - margin + (float)fx_d;
		const float py = y - margin + (float)fy_d;

		const float sz = (1.9f + 3.1f * depth) * size_scale;
		const float twinkle = 0.78f + 0.22f * sinf(t * 2.4f + r3 * 12.0f);
		uint32_t a = (uint32_t)((0x50 + 0x98 * depth) * alpha_scale * twinkle);
		if (a > 0xFFu)
			a = 0xFFu;
		const uint32_t rgb = (r3 > 0.65f) ? 0xDDF4FFu : 0xFFFFFFu;
		if (bliz > 0.20f && depth > 0.56f) {
			const float dx_t = cur_wind * vx_base * 0.014f * bliz;
			const float dy_t = cur_storm * vy_base * 0.014f * bliz;
			const uint32_t ta = (uint32_t)((float)a * 0.42f * bliz);
			const float tsz = sz * 0.78f;
			ui_quad(px - dx_t + (sz - tsz) * 0.5f, py - dy_t + (sz - tsz) * 0.5f, tsz, tsz, tsz * 0.5f, 0.0f,
				(ta << 24) | rgb);
		}
		const uint32_t col = (a << 24) | rgb;
		ui_quad(px, py, sz, sz, sz * 0.5f, 0.0f, col);
		if (with_glints && depth > 0.78f && bliz < 0.55f) {
			const float gx = px + sz * 0.5f;
			const float gy = py + sz * 0.5f;
			const float arm = sz * 1.15f;
			const uint32_t gcol = ((a / 2u) << 24) | 0xE8F8FFu;
			ui_quad(gx - arm, gy - 0.6f, arm * 2.0f, 1.2f, 0.6f, 0.0f, gcol);
			ui_quad(gx - 0.6f, gy - arm, 1.2f, arm * 2.0f, 0.6f, 0.0f, gcol);
		}
	}
	ui_clip_pop();
}

static void draw_shell_bg(float fw, float fh)
{
	if (!A.cfg.winter) {
		ui_quad(0.0f, 0.0f, fw, fh, 0.0f, 0.0f, UIM_BG);
		return;
	}
	const float t = winter_time();
	ui_grad_v(0.0f, 0.0f, fw, fh, 0.0f, 0xFF050B16u, 0xFF0A1426u);

	// Soft drifting northern lights glow across the winter night sky.
	const float drift = 42.0f * sinf(t * 0.24f);
	ui_glow(220.0f + drift, 90.0f, 440.0f, 220.0f, 0x2038BDF8u, 1);
	ui_glow(fw * 0.62f - drift * 0.8f, 60.0f, 520.0f, 210.0f, 0x1A2DD4BFu, 1);
	ui_glow(fw - 180.0f + drift * 0.5f, fh * 0.35f, 380.0f, 240.0f, 0x18818CF8u, 1);

	// Subtle twinkling stars along the upper sidebar and edges.
	for (int i = 0; i < 22; i++) {
		const uint32_t s = 9001u + (uint32_t)i * 1307u;
		const float sx = winter_hash(s) * fw;
		const float sy = winter_hash(s + 1u) * fh * 0.58f;
		const float ph = winter_hash(s + 2u) * 6.283f;
		const float sz = 1.6f + 1.6f * winter_hash(s + 3u);
		const uint32_t a = (uint32_t)(0x22 + 0x56 * (0.5f + 0.5f * sinf(t * 1.9f + ph)));
		ui_quad(sx, sy, sz, sz, sz * 0.5f, 0.0f, (a << 24) | 0xE6F4FFu);
	}

	draw_winter_snow_layer(0.0f, 0.0f, fw, fh, winter_flake_count(0), 0.72f, 0.95f, 0.88f, 100u, 0);
}

static void draw_snow_corner(float anchor_x, float y, float r, int side, float h0, float yoff0, uint32_t col)
{
	if (r < 4.0f)
		return;
	const float max_ang = r >= 14.0f ? 0.80f : 0.64f;
	int steps = (int)(r * max_ang / 1.4f) + 1;
	if (steps < 5)
		steps = 5;
	if (steps > 11)
		steps = 11;
	const float sgn = side < 0 ? -1.0f : 1.0f;
	for (int k = 0; k <= steps; k++) {
		const float t = (float)k / (float)steps;
		const float ang = max_ang * t;
		const float inv = t < 1.0f ? (1.0f - t) : 0.0f;
		const float fade = powf(inv, 0.78f);
		const float sz = h0 * (0.20f + 0.80f * fade);
		if (sz < 0.9f)
			continue;
		const float cx = anchor_x + sgn * sinf(ang) * r;
		const float cy = (y + r - cosf(ang) * r) + yoff0 * (1.0f - 0.65f * t);
		ui_quad(cx - sz * 0.5f, cy - sz * 0.5f, sz, sz, sz * 0.5f, 0.0f, col);
	}
}

// Fluffy layered snowdrift resting strictly along a panel's top edge and curving down its rounded corners.
static void draw_snow_cap(float x, float y, float w, float corner_r, float h_max, int with_icicles, uint32_t seed)
{
	if (!A.cfg.winter || w < 16.0f)
		return;
	float r = corner_r;
	if (r < 0.0f)
		r = 0.0f;
	if (r > w * 0.45f)
		r = w * 0.45f;
	const float fl = x + r;
	const float fr = x + w - r;
	const float sw = fr - fl;
	if (sw < 4.0f)
		return;

	const float base_h = h_max * 0.56f;
	const float top_h = h_max * 0.38f;
	const float base_y_off = 0.65f;
	const float top_y_off = -0.35f;
	const float bot_line = y + base_y_off + base_h * 0.5f;
	const uint32_t col_ice = 0xFFD0EAFFu;
	const uint32_t col_top = 0xFFFFFFFFu;

	// Soft shadow tucked directly beneath the flat top rim.
	if (sw > 4.0f)
		ui_quad(fl + 2.0f, y + 1.5f, sw - 4.0f, base_h + 1.3f, (base_h + 1.3f) * 0.5f, 0.0f, 0x26000816u);

	const float step = sw <= 360.0f ? 22.0f : 32.0f;
	int n = (int)(sw / step);
	if (n < 2)
		n = 2;
	const float dx = sw / (float)n;

	// Layer 0: cool ice-blue shaded underside; Layer 1: crisp pure-white sunlit snow crest on top.
	for (int layer = 0; layer < 2; layer++) {
		const uint32_t col = layer == 0 ? col_ice : col_top;
		const float h0 = layer == 0 ? base_h : top_h;
		const float yoff0 = layer == 0 ? base_y_off : top_y_off;
		const float end_r = r >= 4.0f ? 0.0f : h0 * 0.5f;
		ui_quad(fl, y + yoff0 - h0 * 0.5f, sw, h0, end_r, 0.0f, col);

		const float extra = h_max * (layer == 0 ? 0.58f : 0.62f);
		for (int i = 0; i <= n; i++) {
			const float base_cx = fl + (float)i * dx;
			const float jit_x = (winter_hash(seed + (uint32_t)i * 17u) - 0.5f) * dx * 0.42f;
			float cx = base_cx + jit_x;
			if (cx < fl + 4.0f)
				cx = fl + 4.0f;
			if (cx > fr - 4.0f)
				cx = fr - 4.0f;
			const float u = (cx - fl) / sw;
			const float w1 = 0.5f + 0.5f * sinf(u * (sw / 36.0f) + (float)seed * 0.73f);
			const float w2 = 0.5f + 0.5f * sinf(u * (sw / 17.0f) + (float)seed * 1.91f);
			const float jit = winter_hash(seed + (uint32_t)i * 31u);
			const float mound = (0.34f + 0.46f * w1 + 0.20f * w2) * (0.85f + 0.30f * jit);
			const float pw = dx * (1.42f + 0.46f * winter_hash(seed + (uint32_t)i * 53u));
			const float l = (cx - pw * 0.5f) < (fl + 3.0f) ? (fl + 3.0f) : (cx - pw * 0.5f);
			const float rr = (cx + pw * 0.5f) > (fr - 3.0f) ? (fr - 3.0f) : (cx + pw * 0.5f);
			const float aw = rr - l;
			if (aw < 4.0f)
				continue;
			const float edge_dist = (cx - fl) < (fr - cx) ? (cx - fl) : (fr - cx);
			float taper = (edge_dist - 8.0f) / 26.0f;
			if (taper <= 0.05f)
				continue;
			if (taper > 1.0f)
				taper = 1.0f;
			const float ph = h0 + extra * mound * taper;
			float qy;
			if (layer == 0) {
				const float dip = (mound > 0.78f && h_max >= 5.0f ? 1.1f : 0.0f) * taper;
				qy = bot_line + dip - ph;
			} else {
				qy = (bot_line - base_h * 0.32f) - ph;
			}
			const float mr = (aw < ph ? aw : ph) * 0.5f;
			ui_quad(l, qy, aw, ph, mr, 0.0f, col);
		}
		draw_snow_corner(fl, y, r, -1, h0, yoff0, col);
		draw_snow_corner(fr, y, r, 1, h0, yoff0, col);
	}

	// Optional delicate translucent icicles strictly inside the flat rim.
	if (with_icicles) {
		int ic_n = (int)(sw / 32.0f);
		if (ic_n < 1)
			ic_n = 1;
		const float ic_dx = sw / (float)ic_n;
		for (int i = 1; i < ic_n; i++) {
			const float rv = winter_hash(seed + 401u + (uint32_t)i * 97u);
			if (rv < 0.62f)
				continue;
			const float cx = fl + (float)i * ic_dx + (winter_hash(seed + (uint32_t)i * 19u) - 0.5f) * ic_dx * 0.55f;
			if (cx < fl + 8.0f || cx > fr - 8.0f)
				continue;
			const float ih = 5.0f + 8.5f * ((rv - 0.62f) / 0.38f);
			ui_quad(cx - 1.5f, bot_line - 0.8f, 3.0f, ih * 0.62f, 1.4f, 0.0f, 0x9AE0F2FEu);
			ui_quad(cx - 0.9f, bot_line - 0.8f + ih * 0.35f, 1.8f, ih * 0.65f, 0.9f, 0.0f, 0x6CFFFFFFu);
		}
	}
}

// Cozy warm-and-icy twinkling festive garland draped gently along a top edge.
static void draw_winter_garland(float x, float y, float w, float corner_r, uint32_t seed)
{
	if (!A.cfg.winter || !A.cfg.garland || w < 80.0f)
		return;
	static const uint32_t palette[5] = {
		0xFED42Bu, // warm Yandex amber gold
		0xFB7185u, // cozy ruby rose
		0x38BDF8u, // crisp arctic sky blue
		0x34D399u, // pine mint emerald
		0xFEF3C7u, // soft warm ivory
	};
	const float t = winter_time();
	const float pad = corner_r > 0.0f ? (corner_r + 8.0f) : 14.0f;
	const float sx = x + pad;
	const float sw = w - pad * 2.0f;
	if (sw < 48.0f)
		return;
	int count = (int)(sw / 54.0f);
	if (count < 3)
		count = 3;
	if (count > 22)
		count = 22;
	const float dx = sw / (float)(count - 1);

	for (int i = 0; i < count; i++) {
		const float u = (float)i / (float)(count - 1);
		// Gentle scalloped droop (3 swags on wide panels, 1 swag on sidebar).
		const float swags = sw > 480.0f ? 4.0f : 1.0f;
		const float phase_s = fmodf(u * swags, 1.0f);
		const float sag = 4.0f * phase_s * (1.0f - phase_s) * 5.8f;
		const float bx = sx + (float)i * dx;
		const float by = y + 1.5f + sag;

		if (i + 1 < count) {
			const float u2 = (float)(i + 1) / (float)(count - 1);
			const float p2 = fmodf(u2 * swags, 1.0f);
			const float sag2 = 4.0f * p2 * (1.0f - p2) * 5.8f;
			const float my = y + 1.5f + (sag + sag2) * 0.5f;
			ui_quad(bx, my, dx, 1.2f, 0.5f, 0.0f, 0x3C94A3B8u);
		}

		const uint32_t rgb = palette[(i + (int)seed) % 5];
		const float pulse = 0.42f + 0.58f * (0.5f + 0.5f * sinf(t * 2.2f + (float)i * 1.43f + (float)seed));
		const uint32_t ga = (uint32_t)(0x42 * pulse);
		const uint32_t ba = (uint32_t)(0xA8 + 0x57 * pulse);
		ui_glow(bx, by + 3.5f, 16.0f, 16.0f, (ga << 24) | rgb, 1);
		ui_quad(bx - 2.3f, by + 0.8f, 4.6f, 5.8f, 2.3f, 0.0f, (ba << 24) | rgb);
		ui_quad(bx - 1.0f, by + 2.0f, 1.6f, 1.6f, 0.8f, 0.0f, ((ba / 2u) << 24) | 0xFFFFFFu);
	}
}

static void draw_winter_panel_trim(
	float x, float y, float w, float corner_r, int with_garland, int with_icicles, uint32_t seed)
{
	if (!A.cfg.winter)
		return;
	if (with_garland)
		draw_winter_garland(x, y + 1.0f, w, corner_r, seed);
	draw_snow_cap(x, y, w, corner_r, with_icicles ? 7.2f : 5.2f, with_icicles, seed);
}

static void draw_sidebar(float panel_bottom)
{
	const int intro_shift = A.cfg.animations && AN.intro_t < 0.999f;
	if (intro_shift) {
		const float ie = anim_ease_out4(intro_prog(2.20f, 2.78f));
		ui_xform_push(-(1.0f - ie) * 26.0f, 0.0f, ie);
	}
	// Subtle decorative garland at top of sidebar in winter mode.
	if (A.cfg.winter)
		draw_winter_garland(12.0f, 1.0f, 204.0f, 0.0f, 11u);

	// Brand lockup directly on shell (1:1 pre-filtered 40x40 official Yandex Music starburst).
	ui_icon(UI_ICON_STARBURST_40, 18.0f, 21.0f, 40.0f, UIM_AMBER);
	if (A.cfg.winter) {
		const float pulse = 0.65f + 0.35f * sinf(winter_time() * 2.6f);
		draw_snowflake_mark(55.0f, 23.0f, 5.2f, ((uint32_t)(0xB0 + 0x48 * pulse) << 24) | 0xBAE6FDu);
		draw_snowflake_mark(198.0f, 30.0f, 4.0f, ((uint32_t)(0x78 + 0x48 * (1.0f - pulse)) << 24) | 0xE0F2FEu);
	}
	ui_font_draw(UI_FONT_LG, 66.0f, 20.0f, UIM_AMBER, "Яндекс");
	ui_font_draw(UI_FONT_LG, 66.0f, 39.0f, UIM_AMBER, "Музыка");
	// Subtle "360" tag beside brand to identify the Xbox 360 client.
	ui_quad(156.0f, 44.0f, 30.0f, 16.0f, 4.0f, 0.0f, A.cfg.winter ? 0xFF142238u : 0xFF1A1A1E);
	ui_rect_stroke(156.0f, 44.0f, 30.0f, 16.0f, 4.0f, 1.0f, A.cfg.winter ? 0x44BAE6FDu : 0x22FFFFFF);
	text_centered_in(UI_FONT_XS, 156.0f, 30.0f, text_cy(UI_FONT_XS, 44.0f, 16.0f) - 0.5f,
		A.cfg.winter ? 0xFFBAE6FDu : 0xFF8C8C96, "360");

	static const struct {
		UiIconId icon_idle;
		UiIconId icon_active;
		const char *label;
	} nav[6] = {
		{ UI_ICON_SEARCH, UI_ICON_SEARCH_FILL, "Поиск" },
		{ UI_ICON_HOME, UI_ICON_HOME_FILL, "Главная" },
		{ UI_ICON_WAVE, UI_ICON_WAVE, "Моя волна" },
		{ UI_ICON_MUSIC_NAV, UI_ICON_MUSIC_NAV, "Плейлисты" },
		{ UI_ICON_CHART, UI_ICON_CHART, "Чарты" },
		{ UI_ICON_HEART, UI_ICON_HEART_FILL, "Мне нравится" },
	};

	const float foot_y = panel_bottom - 122.0f;
	const uint32_t pill_focus = A.cfg.winter ? 0xFF1A2A44u : 0xFF222227;
	const uint32_t pill_active = A.cfg.winter ? 0xFF122036u : 0xFF161619;
	const uint32_t col_idle = A.cfg.winter ? 0xFF9FB4CCu : 0xFF8A8A94;

	// Sliding active & focus pills in the sidebar.
	int act_idx = -1;
	for (int i = 0; i < NAV_COUNT; i++)
		if (NAV_ORDER[i] == A.screen)
			act_idx = i;
	const float act_ty = act_idx >= 0
		? (NAV_ORDER[act_idx] == SCR_SETTINGS ? (foot_y - 50.0f) : (94.0f + (float)act_idx * 46.0f))
		: AN.side_act_y;
	const float foc_ty = (A.nav_sel >= 0 && A.nav_sel < NAV_COUNT && NAV_ORDER[A.nav_sel] == SCR_SETTINGS)
		? (foot_y - 50.0f)
		: (94.0f + (float)A.nav_sel * 46.0f);
	if (!AN.side_init) {
		AN.side_init = 1;
		AN.side_act_y = act_idx >= 0 ? act_ty : 94.0f;
		AN.side_act_v = 0.0f;
		AN.side_act_a = act_idx >= 0 ? 1.0f : 0.0f;
		AN.side_foc_y = foc_ty;
		AN.side_foc_v = 0.0f;
		AN.side_foc_a = A.nav_focus ? 1.0f : 0.0f;
		for (int i = 0; i < NAV_COUNT; i++)
			AN.side_item_t[i] = (A.screen == NAV_ORDER[i] || (A.nav_focus && A.nav_sel == i)) ? 1.0f : 0.0f;
	} else {
		if (act_idx >= 0)
			anim_spring(&AN.side_act_y, &AN.side_act_v, act_ty, 0.075f, 0.15f);
		else
			AN.side_act_v = 0.0f;
		AN.side_act_a = anim_damp(AN.side_act_a, act_idx >= 0 ? 1.0f : 0.0f, 15.0f, 0.005f);
		if (A.nav_focus)
			anim_spring(&AN.side_foc_y, &AN.side_foc_v, foc_ty, 0.062f, 0.15f);
		else if (AN.side_foc_a <= 0.01f) {
			AN.side_foc_y = foc_ty;
			AN.side_foc_v = 0.0f;
		}
		AN.side_foc_a = anim_damp(AN.side_foc_a, A.nav_focus ? 1.0f : 0.0f, 18.0f, 0.005f);
		for (int i = 0; i < NAV_COUNT; i++) {
			const float tgt = (A.screen == NAV_ORDER[i] || (A.nav_focus && A.nav_sel == i)) ? 1.0f : 0.0f;
			AN.side_item_t[i] = anim_damp(AN.side_item_t[i], tgt, 16.0f, 0.005f);
		}
	}
	if (AN.side_act_a > 0.01f) {
		ui_quad(14.0f, AN.side_act_y, 200.0f, 40.0f, 12.0f, 0.0f,
			ui_with_alpha(pill_active, (uint32_t)(255.0f * AN.side_act_a)));
		if (A.cfg.winter)
			ui_rect_stroke(14.0f, AN.side_act_y, 200.0f, 40.0f, 12.0f, 1.0f,
				ui_with_alpha(0x00BAE6FDu, (uint32_t)(0x28 * AN.side_act_a)));
	}
	if (AN.side_foc_a > 0.01f) {
		ui_quad(14.0f, AN.side_foc_y, 200.0f, 40.0f, 12.0f, 0.0f,
			ui_with_alpha(pill_focus, (uint32_t)(255.0f * AN.side_foc_a)));
		ui_rect_stroke(14.0f, AN.side_foc_y, 200.0f, 40.0f, 12.0f, 1.5f,
			ui_with_alpha(UIM_FOCUS, (uint32_t)(0xE8 * AN.side_foc_a)));
	}

	for (int i = 0; i < NAV_COUNT; i++) {
		const Screen scr = NAV_ORDER[i];
		const int is_settings = (scr == SCR_SETTINGS);
		const float y = is_settings ? (foot_y - 50.0f) : (94.0f + (float)i * 46.0f);
		if (is_settings)
			ui_quad(22.0f, y - 10.0f, 184.0f, 1.0f, 0.0f, 0.0f, A.cfg.winter ? 0x22BAE6FDu : UIM_DIVIDER);
		const int active = A.screen == scr;
		const uint32_t fg = ui_lerp_argb(col_idle, UIM_TEXT, AN.side_item_t[i]);
		if (is_settings) {
			const uint32_t ico_col = active ? (A.cfg.winter ? 0xFF7DD3FCu : UIM_AMBER) : fg;
			draw_settings_icon(29.0f, y + 10.0f, 20.0f, ico_col);
			ui_font_draw(UI_FONT_MD, 60.0f, text_cy(UI_FONT_MD, y, 40.0f) - 0.5f, fg, "Настройки");
			if (A.cfg.winter)
				draw_snowflake_mark(194.0f, y + 20.0f, 4.2f, 0xCC7DD3FCu);
		} else {
			const uint32_t ico_col = (active && scr == SCR_WAVE)
				? UIM_AMBER
				: ((active && scr == SCR_LIKES) ? UIM_HEART
												: ((active && scr == SCR_PLAYLISTS) ? 0xFFA78BFAu : fg));
			ui_icon(active ? nav[i].icon_active : nav[i].icon_idle, 28.0f, y + 9.0f, 22.0f, ico_col);
			ui_font_draw(UI_FONT_MD, 60.0f, text_cy(UI_FONT_MD, y, 40.0f) - 0.5f, fg, nav[i].label);
		}
	}

	// Quiet sidebar footer: connection status + quick repeat/favorite badges (never duplicates the player bar).
	ui_quad(22.0f, foot_y, 184.0f, 1.0f, 0.0f, 0.0f, A.cfg.winter ? 0x28BAE6FDu : UIM_DIVIDER);
	if (A.cfg.winter)
		draw_snow_cap(22.0f, foot_y, 184.0f, 0.0f, 3.4f, 0, 55u);

	const uint32_t dot_col = A.net_state > 0 ? 0xFF34D399 : (A.net_state < 0 ? UIM_TEXT_FAIL : UIM_AMBER);
	const char *net_txt = A.net_state > 0 ? "В сети" : (A.net_state < 0 ? "Нет связи" : "Подключение…");
	ui_quad(24.0f, foot_y + 19.0f, 7.0f, 7.0f, 3.5f, 0.0f, dot_col);
	const float net_y = text_cy(UI_FONT_XS, foot_y + 12.0f, 20.0f);
	ui_font_draw(UI_FONT_XS, 38.0f, net_y, UIM_TEXT_DIM, net_txt);
	if (A.net_state > 0 && A.cfg.speed_mode != 2) {
		const int active_dl = A.rx_bps >= 1024.0;
		if (active_dl || A.cfg.speed_mode == 0) {
			char spd[24];
			if (A.rx_bps >= 1024.0 * 1024.0)
				snprintf(spd, sizeof spd, "%.1f МБ/с", A.rx_bps / (1024.0 * 1024.0));
			else if (active_dl)
				snprintf(spd, sizeof spd, "%.0f КБ/с", A.rx_bps / 1024.0);
			else
				snprintf(spd, sizeof spd, "0 КБ/с");
			text_right_at(UI_FONT_XS, 206.0f, net_y, active_dl ? 0xCCFFFFFF : 0x52FFFFFF, spd);
		}
	}

	const char *rep_txt =
		A.repeat_mode == 1 ? "Повтор: трек" : (A.repeat_mode == 2 ? "Повтор: список" : "Повтор: выкл");
	draw_hint_item(22.0f, foot_y + 52.0f, "RB", "Разделы", 1);
	draw_hint_item(22.0f, foot_y + 80.0f, "LB", rep_txt, 1);
	draw_hint_item(22.0f, foot_y + 108.0f, "Y", "Лайк / 1с скрыть", 1);
	if (intro_shift)
		ui_xform_pop();
}

static void draw_toast(float panel_x, float panel_y, float panel_w)
{
	if (!A.status[0] || A.now > A.status_until)
		return;
	const double rem = A.status_until - A.now;
	const double age = A.now - A.status_since;
	float alpha = 1.0f;
	float slide_y = 0.0f;
	if (A.cfg.animations && age < 0.22) {
		const float e = anim_ease_out((float)(age > 0.0 ? age / 0.22 : 0.0));
		alpha = e;
		slide_y = -(1.0f - e) * 12.0f;
	}
	if (rem < 0.40) {
		const float fo = (float)(rem / 0.40);
		if (fo < alpha)
			alpha = fo;
		if (A.cfg.animations)
			slide_y -= (1.0f - fo) * 6.0f;
	}
	if (alpha <= 0.02f)
		return;
	float tw = 0.0f;
	ui_font_measure(UI_FONT_SM_B, A.status, &tw, NULL);
	const float pill_w = tw + 46.0f;
	const float pill_h = 36.0f;
	const float px = panel_x + panel_w - pill_w - 20.0f;
	const float py = panel_y + 18.0f + slide_y;
	const uint32_t a_bg = (uint32_t)(0xEB * alpha);
	const uint32_t a_fg = (uint32_t)(0xFF * alpha);
	ui_quad(px, py + 2.0f, pill_w, pill_h, 18.0f, 10.0f, ui_with_alpha(0x00000000, (uint32_t)(0x66 * alpha)));
	ui_quad(px, py, pill_w, pill_h, 18.0f, 0.0f, ui_with_alpha(0x00242429, a_bg));
	ui_rect_stroke(px, py, pill_w, pill_h, 18.0f, 1.0f,
		ui_with_alpha(A.status_is_error ? UIM_TEXT_FAIL : 0x00FFFFFF, (uint32_t)(0x30 * alpha)));
	ui_quad(px + 15.0f, py + 14.0f, 8.0f, 8.0f, 4.0f, 0.0f,
		ui_with_alpha(A.status_is_error ? UIM_TEXT_FAIL : UIM_AMBER, a_fg));
	ui_font_draw(UI_FONT_SM_B, px + 31.0f, text_cy(UI_FONT_SM_B, py, pill_h) - 0.5f,
		ui_with_alpha(UIM_TEXT, a_fg), A.status);
}

static void draw_player_bar(uint32_t w, uint32_t h)
{
	const int has_bar = A.loaded || A.track_loading;
	if ((!has_bar && AN.bar_vis <= 0.005f) || AN.bar_vis <= 0.005f)
		return;

	const float bx = (float)SHELL_PAD;
	const float bw = (float)w - (float)SHELL_PAD * 2.0f;
	const float bh = (float)BAR_H;
	const float vis = anim_ease_out(AN.bar_vis);
	const float by = (float)h - bh - (float)SHELL_PAD + (1.0f - vis) * (bh + 18.0f);
	ui_xform_push(0.0f, 0.0f, vis);

	// Resolve current artwork & smoothly interpolate adaptive tint (or return to neutral when disabled).
	const char *const cover_uri = A.track_loading ? A.pending_track.cover_uri : A.current.cover_uri;
	uint32_t target_top = UIM_BAR;
	uint32_t target_bot = UIM_BAR_DARK;
	const XsdkTexture *const tex = cover_uri[0]
		? (A.cfg.adaptive_palette ? cover_find_ex(cover_uri, &target_top, &target_bot) : cover_find(cover_uri))
		: NULL;
	A.bar_top = anim_damp_argb(A.bar_top, target_top, 6.0f);
	A.bar_bot = anim_damp_argb(A.bar_bot, target_bot, 6.0f);

	// Soft elevation shadow + floating rounded cover-tinted bar.
	ui_quad(bx + 2.0f, by + 2.0f, bw - 4.0f, bh - 2.0f, 16.0f, 12.0f, 0x60000000);
	const float frost_t = A.cfg.adaptive_palette ? 0.36f : 0.72f;
	const float frost_b = A.cfg.adaptive_palette ? 0.42f : 0.76f;
	const uint32_t bar_t = A.cfg.winter ? ui_lerp_argb(A.bar_top, 0xFF10223Au, frost_t) : A.bar_top;
	const uint32_t bar_b = A.cfg.winter ? ui_lerp_argb(A.bar_bot, 0xFF0A1526u, frost_b) : A.bar_bot;
	ui_grad_v(bx, by, bw, bh, 16.0f, bar_t, bar_b);
	ui_rect_stroke(bx, by, bw, bh, 16.0f, 1.0f, A.cfg.winter ? 0x42BAE6FDu : 0x24FFFFFF);

	// Cover art thumbnail (54x54, rounded 8px) with smooth fade-in.
	const float cx = bx + 14.0f;
	const float cy = by + (bh - 54.0f) * 0.5f;
	draw_cover_art(cx, cy, 54.0f, 8.0f, tex, 0x22FFFFFFu);

	if (A.track_loading) {
		const int is_fg_dl = worker_active_kind() == JOB_TRACK && worker_active_seq() == A.pending_track_seq &&
			A.pending_act != PEND_TRACK;
		const uint64_t total = is_fg_dl ? W.progress.total : 0u;
		const uint64_t done = is_fg_dl ? W.progress.done : 0u;
		const int pct = total ? (int)((done * 100u) / total) : -1;
		draw_track_title(UI_FONT_MD, cx + 68.0f, by + 17.0f, 310.0f, UIM_TEXT, A.pending_track.title,
			A.pending_track.explicit_content);
		ui_font_draw_ellipsis(UI_FONT_SM, cx + 68.0f, by + 40.0f, 310.0f, 0xB8FFFFFF,
			A.pending_track.artist[0] ? A.pending_track.artist : "Загрузка…");

		const float rail_w = 420.0f;
		const float rail_x = bx + (bw - rail_w) * 0.5f;
		const float rail_y = by + 48.0f;
		char lbl[48];
		if (pct >= 0)
			snprintf(lbl, sizeof lbl, "Буферизация · %d%%", pct);
		else
			snprintf(lbl, sizeof lbl, "Подключаем поток%s", animated_dots());
		text_centered_in(UI_FONT_SM_B, rail_x, rail_w, by + 20.0f, 0xE6FFFFFF, lbl);
		ui_quad(rail_x, rail_y, rail_w, 5.0f, 2.5f, 0.0f, 0x34FFFFFF);
		if (pct >= 0) {
			AN.dl_frac = anim_damp(AN.dl_frac, (float)pct / 100.0f, 16.0f, 0.002f);
			const float fw = rail_w * AN.dl_frac;
			if (fw > 3.0f)
				ui_quad(rail_x, rail_y, fw, 5.0f, 2.5f, 0.0f, UIM_AMBER);
		} else {
			AN.dl_frac = 0.0f;
			const float seg = 110.0f;
			const float p = 0.5f - 0.5f * cosf((float)frame_no * 0.07f);
			ui_quad(rail_x + (rail_w - seg) * p, rail_y, seg, 5.0f, 2.5f, 0.0f, UIM_AMBER);
		}
		draw_winter_panel_trim(bx, by, bw, 16.0f, 0, 1, 303u);
		ui_xform_pop();
		return;
	}

	const PlayerState ps = player_state();
	const int playing = ps == PLAYER_PLAYING;

	// Left column: track title, artist, heart.
	draw_track_title(UI_FONT_MD, cx + 68.0f, by + 17.0f, 250.0f, UIM_TEXT, A.current.title,
		A.current.explicit_content);
	ui_font_draw_ellipsis(UI_FONT_SM, cx + 68.0f, by + 40.0f, 250.0f, 0xB0FFFFFF,
		A.current.artist[0] ? A.current.artist : "—");
	if (A.current.disliked)
		draw_dislike_mark(cx + 342.0f, by + bh * 0.5f, 8.5f, 0xCC9CA3AFu);
	else
		ui_icon(A.current.liked ? UI_ICON_HEART_FILL : UI_ICON_HEART, cx + 332.0f, by + (bh - 20.0f) * 0.5f, 20.0f,
			A.current.liked ? UIM_HEART : 0x99FFFFFF);

	// Center column: transport controls + slim seek bar with timestamps.
	const float mid_x = bx + bw * 0.5f;
	const float btn_cy = by + 29.0f;
	ui_icon(UI_ICON_PREV, mid_x - 62.0f, btn_cy - 9.0f, 18.0f, 0xB0FFFFFF);
	if (AN.play_pulse > 0.01f) {
		const float pr = 19.0f + (1.0f - AN.play_pulse) * 10.0f;
		ui_rect_stroke(mid_x - pr, btn_cy - pr, pr * 2.0f, pr * 2.0f, pr, 2.0f,
			ui_with_alpha(0x00FFFFFFu, (uint32_t)(0xB0 * AN.play_pulse)));
	}
	ui_quad(mid_x - 19.0f, btn_cy - 19.0f, 38.0f, 38.0f, 19.0f, 0.0f, UIM_TEXT);
	if (playing)
		ui_icon(UI_ICON_PAUSE, mid_x - 9.0f, btn_cy - 9.0f, 18.0f, UIM_TEXT_DARK);
	else
		ui_icon(UI_ICON_PLAY, mid_x - 7.5f, btn_cy - 9.0f, 18.0f, UIM_TEXT_DARK);
	ui_icon(UI_ICON_NEXT, mid_x + 44.0f, btn_cy - 9.0f, 18.0f, 0xB0FFFFFF);

	const UiIconId rep_ico = A.repeat_mode == 1 ? UI_ICON_REPEAT1 : UI_ICON_REPEAT;
	ui_icon(rep_ico, mid_x + 86.0f, btn_cy - 9.0f, 18.0f, A.repeat_mode > 0 ? UIM_AMBER : 0x70FFFFFF);
	if (A.repeat_mode > 0)
		ui_quad(mid_x + 93.0f, btn_cy + 12.0f, 4.0f, 4.0f, 2.0f, 0.0f, UIM_AMBER);

	const int pos_ms = player_position_ms();
	const int p_dur = player_duration_ms();
	const int dur_ms = p_dur > 0 ? p_dur : A.current.duration_ms;
	const float raw_frac = dur_ms > 0 ? fmaxf(0.0f, fminf(1.0f, (float)pos_ms / (float)dur_ms)) : 0.0f;
	if (strcmp(AN.play_track_id, A.current.id) != 0) {
		snprintf(AN.play_track_id, sizeof AN.play_track_id, "%s", A.current.id);
		AN.play_frac = raw_frac;
	} else {
		AN.play_frac = anim_damp(AN.play_frac, raw_frac, 22.0f, 0.0005f);
	}
	const float frac = AN.play_frac;
	char pos_s[16];
	char dur_s[16];
	format_ms(pos_ms, pos_s, sizeof pos_s);
	format_ms(dur_ms, dur_s, sizeof dur_s);

	const float rail_w = 344.0f;
	const float rail_x = mid_x - rail_w * 0.5f;
	const float rail_y = by + 58.0f;
	const int streaming = player_is_streaming();
	const float raw_buf = streaming ? player_buffered_frac() : 1.0f;
	if (!streaming)
		AN.buf_frac = 1.0f;
	else
		AN.buf_frac = anim_damp(AN.buf_frac, raw_buf, 14.0f, 0.001f);
	const float buf_frac = AN.buf_frac > frac ? AN.buf_frac : frac;
	text_right_at(UI_FONT_XS, rail_x - 10.0f, text_cy(UI_FONT_XS, rail_y, 4.0f) - 0.5f, 0xA8FFFFFF, pos_s);
	ui_quad(rail_x, rail_y, rail_w, 4.0f, 2.0f, 0.0f, 0x2EFFFFFF);
	if (streaming && buf_frac > 0.002f && buf_frac < 0.999f)
		ui_quad(rail_x, rail_y, rail_w * buf_frac, 4.0f, 2.0f, 0.0f, 0x62FFFFFF);
	if (frac > 0.002f)
		ui_quad(rail_x, rail_y, rail_w * frac, 4.0f, 2.0f, 0.0f, UIM_TEXT);
	ui_quad(rail_x + rail_w * frac - 5.0f, rail_y - 3.0f, 10.0f, 10.0f, 5.0f, 0.0f, UIM_TEXT);
	ui_font_draw(UI_FONT_XS, rail_x + rail_w + 10.0f, text_cy(UI_FONT_XS, rail_y, 4.0f) - 0.5f, 0xA8FFFFFF, dur_s);

	// Right column: source/preview/buffering pill + frosted controller hints that adapt to the tinted bar.
	const float right_x = bx + bw - 20.0f;
	const int buffering = player_is_buffering();
	const int warn_pill = A.current_preview || buffering;
	const char *badge = buffering ? "Буферизация…"
		: (A.current_preview ? "Превью" : (ps == PLAYER_PAUSED ? "Пауза" : A.current_source));
	if (badge && badge[0]) {
		float bw_t = 0.0f;
		ui_font_measure(UI_FONT_XS, badge, &bw_t, NULL);
		float pw = bw_t + 20.0f;
		if (pw > 210.0f)
			pw = 210.0f;
		const float px = right_x - pw;
		const float py = by + 16.0f;
		ui_quad(px, py, pw, 22.0f, 11.0f, 0.0f, warn_pill ? 0x36FED42B : 0x22FFFFFF);
		ui_font_draw_ellipsis(UI_FONT_XS, px + 10.0f, text_cy(UI_FONT_XS, py, 22.0f) - 0.5f, pw - 20.0f,
			warn_pill ? UIM_AMBER : 0xDCFFFFFF, badge);
	}
	char seek_lbl[16];
	snprintf(seek_lbl, sizeof seek_lbl, "±%dс", A.cfg.seek_step_s);
	const char *const lyr_lbl = A.lyrics_open ? "Скрыть" : "Текст";
	const char *const play_lbl = playing ? "Пауза" : "Играть";
	const float hgap = 10.0f;
	const float w_skip = draw_hint_item_ex(0.0f, by + 55.0f, "RS↑↓", "Трек", 1, 0);
	const float w_seek = draw_hint_item_ex(0.0f, by + 55.0f, "RS←→", seek_lbl, 1, 0);
	const float w_play = draw_hint_item_ex(0.0f, by + 55.0f, "RS", play_lbl, 1, 0);
	const float w_lyr = draw_hint_item_ex(0.0f, by + 55.0f, "LT", lyr_lbl, 1, 0);
	float hx = right_x - w_skip;
	draw_hint_item_ex(hx, by + 55.0f, "RS↑↓", "Трек", 1, 1);
	hx -= hgap + w_seek;
	draw_hint_item_ex(hx, by + 55.0f, "RS←→", seek_lbl, 1, 1);
	hx -= hgap + w_play;
	draw_hint_item_ex(hx, by + 55.0f, "RS", play_lbl, 1, 1);
	hx -= hgap + w_lyr;
	draw_hint_item_ex(hx, by + 55.0f, "LT", lyr_lbl, 1, 1);
	draw_winter_panel_trim(bx, by, bw, 16.0f, 0, 1, 303u);
	ui_xform_pop();
}

/* ----------------------------------------------------------- screens */

static void draw_auth(uint32_t w, uint32_t h)
{
	const float fw = (float)w;
	const float fh = (float)h;
	draw_shell_bg(fw, fh);

	// Soft subtle Yandex Music ambient glow blooming behind the card.
	ui_glow(fw * 0.5f - 190.0f, fh * 0.42f, 380.0f, 300.0f, A.cfg.winter ? 0x3438BDF8u : 0x3CFF2E7A, 1);
	ui_glow(fw * 0.5f + 200.0f, fh * 0.48f, 350.0f, 270.0f, A.cfg.winter ? 0x2E818CF8u : 0x38FED42B, 1);

	const float cw = 540.0f;
	const float ch = 468.0f;
	const float cx = (fw - cw) * 0.5f;
	const float cy = (fh - ch) * 0.5f - 10.0f;

	ui_quad(cx, cy + 8.0f, cw, ch, 24.0f, 28.0f, 0x80000000);
	ui_grad_v(cx, cy, cw, ch, 24.0f, A.cfg.winter ? 0xFF101C32u : 0xFF19191D, A.cfg.winter ? 0xFF0A1222u : 0xFF121215);
	ui_rect_stroke(cx, cy, cw, ch, 24.0f, 1.0f, A.cfg.winter ? 0x42BAE6FDu : 0x20FFFFFF);

	// Brand mark + title.
	ui_icon(UI_ICON_STARBURST, fw * 0.5f - 29.0f, cy + 35.0f, 58.0f, UIM_AMBER);
	text_centered_in(UI_FONT_LG, cx, cw, cy + 104.0f, UIM_TEXT, "Яндекс Музыка");
	text_centered_in(UI_FONT_SM, cx, cw, cy + 132.0f, UIM_TEXT_DIM, "Неофициальный клиент для Xbox 360");
	ui_quad(cx + 80.0f, cy + 168.0f, cw - 160.0f, 1.0f, 0.0f, 0.0f, UIM_DIVIDER);

	if (!A.have_code) {
		text_centered_in(UI_FONT_LG, cx, cw, cy + 204.0f, UIM_TEXT, "Войдите в аккаунт");
		text_centered_in(UI_FONT_SM, cx, cw, cy + 236.0f, UIM_TEXT_SUB,
			"Подтвердите вход через Яндекс ID на телефоне или ПК");

		const float bw = 286.0f;
		const float bh = 52.0f;
		const float bx = fw * 0.5f - bw * 0.5f;
		const float by = cy + 296.0f;
		const int busy = worker_busy();
		if (busy) {
			ui_quad(bx, by, bw, bh, 26.0f, 0.0f, 0xFF3A3A40);
		} else {
			ui_quad(bx, by + 2.0f, bw, bh, 26.0f, 14.0f, 0x2EFED42B);
			ui_quad(bx, by, bw, bh, 26.0f, 0.0f, UIM_AMBER);
		}
		const char *lbl = busy ? "Запрашиваем код…" : "Получить код входа";
		float lw = 0.0f;
		ui_font_measure(UI_FONT_MD, lbl, &lw, NULL);
		if (!busy) {
			const float total = 24.0f + 10.0f + lw;
			const float sx = fw * 0.5f - total * 0.5f;
			ui_quad(sx, by + 14.0f, 24.0f, 24.0f, 12.0f, 0.0f, 0x26000000);
			text_centered_in(UI_FONT_XS, sx, 24.0f, text_cy(UI_FONT_XS, by + 14.0f, 24.0f) - 0.5f, UIM_TEXT_DARK, "A");
			ui_font_draw(UI_FONT_MD, sx + 34.0f, text_cy(UI_FONT_MD, by, bh) - 0.5f, UIM_TEXT_DARK, lbl);
		} else {
			text_centered_in(UI_FONT_MD, bx, bw, text_cy(UI_FONT_MD, by, bh) - 0.5f, UIM_TEXT, lbl);
		}
	} else {
		text_centered_in(UI_FONT_SM, cx, cw, cy + 188.0f, UIM_TEXT_SUB, "1. Откройте в браузере");
		float uw = 0.0f;
		ui_font_measure(UI_FONT_MD, A.code.verification_url, &uw, NULL);
		const float pill_w = uw + 48.0f < 260.0f ? 260.0f : uw + 48.0f;
		const float pill_x = fw * 0.5f - pill_w * 0.5f;
		ui_quad(pill_x, cy + 214.0f, pill_w, 40.0f, 12.0f, 0.0f, 0xFF232329);
		ui_rect_stroke(pill_x, cy + 214.0f, pill_w, 40.0f, 12.0f, 1.0f, 0x1EFFFFFF);
		text_centered_in(UI_FONT_MD, pill_x, pill_w, text_cy(UI_FONT_MD, cy + 214.0f, 40.0f) - 0.5f, UIM_TEXT,
			A.code.verification_url);

		text_centered_in(UI_FONT_SM, cx, cw, cy + 272.0f, UIM_TEXT_SUB, "2. Введите одноразовый код");
		const float code_w = ui_font_measure_spaced(UI_FONT_CODE, 6.0f, A.code.user_code);
		const float box_w = code_w + 72.0f < 300.0f ? 300.0f : (code_w + 72.0f > cw - 48.0f ? cw - 48.0f : code_w + 72.0f);
		const float box_x = fw * 0.5f - box_w * 0.5f;
		const float box_y = cy + 298.0f;
		const float pulse = 0.55f + 0.45f * sinf((float)frame_no * 0.08f);
		ui_quad(box_x, box_y, box_w, 82.0f, 16.0f, 0.0f, 0xFF1D1D22);
		ui_rect_stroke(box_x, box_y, box_w, 82.0f, 16.0f, 1.8f,
			ui_with_alpha(UIM_AMBER, (uint32_t)(0x78 + 0x70 * pulse)));
		ui_font_draw_spaced(UI_FONT_CODE, fw * 0.5f - code_w * 0.5f, text_cy(UI_FONT_CODE, box_y, 82.0f), 6.0f,
			UIM_AMBER, A.code.user_code);

		char line[96];
		const double left = A.expires_at - A.now;
		if (left > 0.0) {
			const int sec = (int)left;
			snprintf(line, sizeof line, "Ждём подтверждение  ·  ещё %d:%02d", sec / 60, sec % 60);
			float lw = 0.0f;
			ui_font_measure(UI_FONT_SM, line, &lw, NULL);
			const float total = 7.0f + 9.0f + lw;
			const float sx = fw * 0.5f - total * 0.5f;
			ui_quad(sx, cy + 404.0f, 7.0f, 7.0f, 3.5f, 0.0f,
				ui_with_alpha(UIM_AMBER, (uint32_t)(0x70 + 0x8F * pulse)));
			ui_font_draw(UI_FONT_SM, sx + 16.0f, cy + 398.0f, UIM_TEXT_SUB, line);
		} else {
			snprintf(line, sizeof line, "Код истёк — нажмите A, чтобы получить новый");
			text_centered_in(UI_FONT_SM, cx, cw, cy + 398.0f, UIM_AMBER, line);
		}
	}

	if (A.status[0] && A.status_is_error)
		text_centered_in(UI_FONT_SM, cx + 24.0f, cw - 48.0f, cy + 432.0f, UIM_TEXT_FAIL, A.status);

	draw_winter_panel_trim(cx, cy, cw, 24.0f, 1, 1, 901u);

	static const HintPair hints[] = { { "A", "Код входа" } };
	draw_hint_row(0.0f, fw, fh - 34.0f, hints, 1);
}

static void draw_home(uint32_t w, uint32_t h)
{
	const float fw = (float)w;
	const float fh = (float)h;
	const float panel_x = (float)SIDEBAR_W;
	const float panel_y = (float)SHELL_PAD;
	const float panel_w = fw - panel_x - (float)SHELL_PAD;
	const float panel_bottom = ui_panel_bottom(h);
	const float panel_h = panel_bottom - panel_y;

	draw_shell_bg(fw, fh);
	draw_sidebar(panel_bottom);

	// Rounded dark main panel.
	ui_grad_v(panel_x, panel_y, panel_w, panel_h, 16.0f, panel_bg_top(), panel_bg_bot());
	if (A.cfg.winter) {
		ui_clip_push((int32_t)panel_x + 2, (int32_t)panel_y + 2, (int32_t)panel_w - 4, (int32_t)panel_h - 4);
		ui_glow(panel_x + panel_w * 0.5f, panel_y + 90.0f, 520.0f, 220.0f, 0x1A38BDF8u, 1);
		ui_clip_pop();
		draw_winter_snow_layer(panel_x + 2.0f, panel_y + 2.0f, panel_w - 4.0f, panel_h - 4.0f,
			winter_flake_count(1), 0.42f, 0.85f, 0.72f, 200u, 0);
	}
	anim_panel_push(panel_x, panel_y, panel_w, panel_h);

	// Hero "Моя волна" stage, adapting smoothly to the number of bottom strips (playlists + favorite artists).
	clamp_home_pl_sel();
	clamp_home_artist_sel();
	int home_pl_tab = 0;
	const YmPlaylistList *const home_pl = home_playlist_list(&home_pl_tab);
	const int has_pl = home_pl != NULL && home_pl->count > 0;
	const int has_artists = A.liked_artists.count > 0;
	const int strip_rows = (has_pl ? 1 : 0) + (has_artists ? 1 : 0);
	const float hero_h_full = strip_rows == 2 ? 314.0f : (strip_rows == 1 ? 372.0f : 446.0f);
	const float hero_h_bar = strip_rows == 2 ? 248.0f : (strip_rows == 1 ? 308.0f : 388.0f);
	const float hero_h_tgt = hero_h_full + (hero_h_bar - hero_h_full) * AN.bar_vis;
	if (!AN.home_hero_h_init || !A.cfg.animations) {
		AN.home_hero_h = hero_h_tgt;
		AN.home_hero_h_init = 1;
	} else {
		AN.home_hero_h = anim_damp(AN.home_hero_h, hero_h_tgt, 12.0f, 0.25f);
	}
	const float hero_h = AN.home_hero_h;
	const float wave_cx = panel_x + panel_w * 0.5f;
	const float wave_cy = panel_y + hero_h * 0.49f;
	const int wave_playing = A.loaded && A.wave_mode && player_state() == PLAYER_PLAYING;
	const int wave_focused = !A.nav_focus && A.home_sel == 0;
	AN.home_hero = anim_damp(AN.home_hero, wave_focused ? 1.0f : 0.0f, 16.0f, 0.005f);

	ui_clip_push((int32_t)panel_x + 1, (int32_t)panel_y + 1, (int32_t)panel_w - 2, (int32_t)hero_h + 44);
	float ws = hero_h / 340.0f;
	if (ws < 0.78f)
		ws = 0.78f;
	if (ws > 1.14f)
		ws = 1.14f;
	draw_wave_aura(wave_cx, wave_cy, ws, wave_playing || wave_focused);
	// Soft fade into panel surface along the bottom of the hero band.
	ui_grad_v(panel_x, panel_y + hero_h - 48.0f, panel_w, 92.0f, 0.0f, 0x00141414, UIM_PANEL);
	ui_clip_pop();

	// Centered "▶ Моя волна" trigger right over the radiant core, with sleek translucent glass pill when focused.
	const char *hero_title = "Моя волна";
	float htw = 0.0f;
	ui_font_measure(UI_FONT_XL, hero_title, &htw, NULL);
	const float ico_sz = 28.0f;
	const float lock_w = ico_sz + 14.0f + htw;
	const float pill_w = lock_w + 52.0f;
	const float pill_h = 60.0f;
	const float pill_x = wave_cx - pill_w * 0.5f;
	const float pill_y = wave_cy - pill_h * 0.5f - 10.0f - AN.home_hero * 2.5f;
	ui_quad(pill_x, pill_y, pill_w, pill_h, pill_h * 0.5f, 0.0f,
		ui_lerp_argb(0x1E000000u, 0x42000000u, AN.home_hero));
	if (AN.home_hero > 0.01f)
		ui_rect_stroke(pill_x, pill_y, pill_w, pill_h, pill_h * 0.5f, 1.8f,
			ui_with_alpha(0x00FFFFFFu, (uint32_t)(0xDC * AN.home_hero)));
	const float lock_x = wave_cx - lock_w * 0.5f;
	const float text_y = text_cy(UI_FONT_XL, pill_y, pill_h) - 1.5f;
	const float ico_y = pill_y + (pill_h - ico_sz) * 0.5f;
	const UiIconId hero_ico = wave_playing ? UI_ICON_PAUSE : UI_ICON_PLAY;
	ui_icon(hero_ico, lock_x + 1.0f, ico_y + 1.5f, ico_sz, 0x55000000);
	ui_icon(hero_ico, lock_x, ico_y, ico_sz, 0xFFFFFFFFu);
	ui_font_draw(UI_FONT_XL, lock_x + ico_sz + 14.0f, text_y + 1.5f, 0x55000000, hero_title);
	ui_font_draw(UI_FONT_XL, lock_x + ico_sz + 14.0f, text_y, 0xFFFFFFFFu, hero_title);

	const char *sub_pill = wave_playing ? "В эфире · открыть волну" : "Персональный поток";
	float spw = 0.0f;
	ui_font_measure(UI_FONT_SM_B, sub_pill, &spw, NULL);
	const float sub_w = spw + 20.0f + 8.0f + 26.0f;
	const float sub_h = 30.0f;
	const float sub_x = wave_cx - sub_w * 0.5f;
	const float sub_y = pill_y + pill_h + 14.0f;
	ui_quad(sub_x, sub_y, sub_w, sub_h, sub_h * 0.5f, 0.0f, 0x52000000);
	ui_rect_stroke(sub_x, sub_y, sub_w, sub_h, sub_h * 0.5f, 1.0f, 0x2AFFFFFF);
	draw_inline_cap(sub_x + 11.0f, sub_y + sub_h * 0.5f, "A", 0);
	ui_font_draw(UI_FONT_SM_B, sub_x + 39.0f, text_cy(UI_FONT_SM_B, sub_y, sub_h) - 0.5f, 0xF0FFFFFF, sub_pill);

	// Section heading + two horizontal Yandex Music shortcut cards (like "Мне нравится >" / "История >").
	const float pad_x = 32.0f;
	const float inner_x = panel_x + pad_x;
	const float inner_w = panel_w - pad_x * 2.0f;
	const float sec_y = panel_y + hero_h + (strip_rows == 2 ? 2.0f : 4.0f);
	ui_font_draw(UI_FONT_LG, inner_x, sec_y, UIM_TEXT, "Обзор и поиск");

	const float gap = 14.0f;
	const float card_w = (inner_w - gap * 2.0f) / 3.0f;
	const float card_h = strip_rows == 2 ? 78.0f : (strip_rows == 1 ? 88.0f : 108.0f);
	const float card_y = sec_y + (strip_rows == 2 ? 30.0f : 34.0f);
	const int intro_stag = A.cfg.animations && AN.intro_t < 0.999f;
	if (intro_stag) {
		const float ce = anim_ease_out4(intro_prog(2.38f, 2.94f));
		ui_xform_push(0.0f, (1.0f - ce) * 16.0f, ce);
	}

	for (int i = 0; i < 3; i++) {
		const float cx = inner_x + (float)i * (card_w + gap);
		const int focused = !A.nav_focus && A.home_sel == (i + 1);
		AN.home_card[i] = anim_damp(AN.home_card[i], focused ? 1.0f : 0.0f, 16.0f, 0.005f);
		const float ht = AN.home_card[i];
		const float cy_l = card_y - ht * 3.5f;
		const uint32_t c_bg = ui_lerp_argb(A.cfg.winter ? 0xFF121F35u : UIM_CARD,
			A.cfg.winter ? 0xFF1C2E4Au : UIM_CARD_HI, ht);
		if (ht > 0.02f)
			ui_quad(cx + 2.0f, cy_l + 4.0f, card_w - 4.0f, card_h, 16.0f, 10.0f,
				ui_with_alpha(0x00000000u, (uint32_t)(0x48 * ht)));
		ui_quad(cx, cy_l, card_w, card_h, 16.0f, 0.0f, c_bg);
		const uint32_t g_lo = i == 0 ? 0x22EC4899u : (i == 1 ? 0x22FF6B2Bu : 0x226366F1u);
		const uint32_t g_hi = i == 0 ? 0x3EEC4899u : (i == 1 ? 0x3CFF6B2Bu : 0x3C6366F1u);
		ui_grad_h(cx, cy_l, 180.0f, card_h, 16.0f, ui_lerp_argb(g_lo, g_hi, ht), 0x001D1D20);
		ui_rect_stroke(cx, cy_l, card_w, card_h, 16.0f, 1.0f + ht, ui_lerp_argb(panel_border_col(), UIM_FOCUS, ht));

		const float tile_s = strip_rows == 2 ? 48.0f : 56.0f;
		const float tile_ico = strip_rows == 2 ? 22.0f : 26.0f;
		const float tile_pad = (tile_s - tile_ico) * 0.5f;
		const float tx = cx + 15.0f;
		const float ty = cy_l + (card_h - tile_s) * 0.5f;
		if (i == 0) {
			ui_grad_4(tx, ty, tile_s, tile_s, 11.0f, 0xFFFB7185, 0xFFEC4899, 0xFF9333EA, 0xFFF43F5E);
			ui_icon(UI_ICON_HEART_FILL, tx + tile_pad, ty + tile_pad, tile_ico, 0xFFFFFFFFu);
		} else if (i == 1) {
			ui_grad_4(tx, ty, tile_s, tile_s, 11.0f, 0xFFFED42B, 0xFFFF8C24, 0xFFE11D48, 0xFFFF4D4D);
			ui_icon(UI_ICON_CHART, tx + tile_pad, ty + tile_pad, tile_ico, 0xFFFFFFFFu);
		} else {
			ui_grad_4(tx, ty, tile_s, tile_s, 11.0f, 0xFF818CF8, 0xFF6366F1, 0xFF4F46E5, 0xFFA855F7);
			ui_icon(UI_ICON_SEARCH_FILL, tx + tile_pad, ty + tile_pad, tile_ico, 0xFFFFFFFFu);
		}

		const char *title = i == 0 ? "Мне нравится" : (i == 1 ? "Чарты" : "Поиск");
		char sub[320];
		if (i == 0) {
			if (A.likes_total > 0)
				snprintf(sub, sizeof sub, "%d %s в коллекции", A.likes_total, ru_tracks_word(A.likes_total));
			else if (A.likes_cache.count > 0)
				snprintf(sub, sizeof sub, "%d %s", A.likes_cache.count, ru_tracks_word(A.likes_cache.count));
			else
				snprintf(sub, sizeof sub, "Любимые треки");
		} else if (i == 1) {
			if (A.charts_cache.count > 0)
				snprintf(sub, sizeof sub, "Топ · %d %s", A.charts_cache.count,
					ru_tracks_word(A.charts_cache.count));
			else
				snprintf(sub, sizeof sub, "Популярное сейчас");
		} else {
			if (A.query[0])
				snprintf(sub, sizeof sub, "Запрос: %s", A.query);
			else
				snprintf(sub, sizeof sub, "Треки и исполнители");
		}
		const float text_x = tx + tile_s + 14.0f;
		const float text_lim = card_w - (tile_s + 66.0f);
		ui_font_draw_ellipsis(UI_FONT_LG, text_x, cy_l + card_h * 0.5f - 23.0f, text_lim, UIM_TEXT, title);
		ui_font_draw_ellipsis(UI_FONT_SM, text_x, cy_l + card_h * 0.5f + 5.0f, text_lim, UIM_TEXT_SUB, sub);
		ui_icon(UI_ICON_CHEVRON_R, cx + card_w - 30.0f + ht * 2.5f, cy_l + (card_h - 18.0f) * 0.5f, 18.0f,
			ui_lerp_argb(UIM_TEXT_DIM, UIM_TEXT, ht));
		draw_winter_panel_trim(cx, cy_l, card_w, 16.0f, 0, 0, 410u + (uint32_t)i * 37u);
	}
	if (intro_stag)
		ui_xform_pop();

	// Bottom strips inside the Home panel: playlists strip (home_sel == 4) + favorite artists strip (home_sel == 5).
	float cur_y = card_y + card_h + 14.0f;
	const float bottom_lim = panel_bottom - 34.0f;

	if (has_pl && (bottom_lim - (cur_y + 18.0f)) >= 58.0f) {
		if (intro_stag) {
			const float pe = anim_ease_out4(intro_prog(2.42f, 2.98f));
			ui_xform_push(0.0f, (1.0f - pe) * 16.0f, pe);
		}
		const int cnt = home_pl->count;
		const int off = A.home_pl_off;
		const int shown = (cnt - off) < 3 ? (cnt - off) : 3;
		const int row_focused = !A.nav_focus && A.home_sel == 4;
		const char *const pl_hdr = home_pl_tab == YM_PL_NEWYEAR ? "НОВОГОДНИЕ ПЛЕЙЛИСТЫ"
			: (home_pl_tab == YM_PL_PERSONAL ? "ПЛЕЙЛИСТЫ ДЛЯ ВАС"
											 : (home_pl_tab == YM_PL_MINE ? "МОИ ПЛЕЙЛИСТЫ" : "ПОДБОРКИ"));
		if (home_pl_tab == YM_PL_NEWYEAR) {
			draw_snowflake_mark(inner_x + 7.0f, cur_y + 6.5f, 4.0f, row_focused ? 0xFF7DD3FCu : 0xB87DD3FCu);
			ui_font_draw(UI_FONT_XS, inner_x + 16.0f, cur_y, row_focused ? 0xFF7DD3FCu : UIM_TEXT_DIM, pl_hdr);
		} else {
			ui_font_draw(UI_FONT_XS, inner_x + 2.0f, cur_y, row_focused ? UIM_AMBER : UIM_TEXT_DIM, pl_hdr);
		}
		char pinfo[64];
		if (cnt > 3)
			snprintf(pinfo, sizeof pinfo, "%s%d–%d из %d%s", off > 0 ? "← " : "", off + 1, off + shown, cnt,
				off + shown < cnt ? " →" : "");
		else
			snprintf(pinfo, sizeof pinfo, "%d %s", cnt, ru_playlists_word(cnt));
		text_right_at(UI_FONT_XS, inner_x + inner_w - 2.0f, cur_y, row_focused ? UIM_TEXT_SUB : UIM_TEXT_DIM, pinfo);

		const float strip_y = cur_y + 18.0f;
		const float pw = (inner_w - 14.0f * 2.0f) / 3.0f;
		const float ph = 70.0f;
		for (int i = 0; i < 3; i++) {
			if (i >= shown) {
				AN.home_pl[i] = 0.0f;
				continue;
			}
			const int pidx = off + i;
			const YmPlaylist *const pl = &home_pl->items[pidx];
			const int focused = row_focused && A.home_pl_sel == pidx;
			AN.home_pl[i] = anim_damp(AN.home_pl[i], focused ? 1.0f : 0.0f, 16.0f, 0.005f);
			const float ht = AN.home_pl[i];
			const float px = inner_x + (float)i * (pw + 14.0f);
			const float py = strip_y - ht * 3.0f;
			if (ht > 0.02f)
				ui_quad(px + 2.0f, py + 4.0f, pw - 4.0f, ph, 14.0f, 10.0f,
					ui_with_alpha(0x00000000u, (uint32_t)(0x48 * ht)));
			const uint32_t bg = ui_lerp_argb(A.cfg.winter ? 0xFF132036u : 0xFF1A1A20u,
				A.cfg.winter ? 0xFF1C2E4Au : 0xFF282832u, ht);
			ui_quad(px, py, pw, ph, 14.0f, 0.0f, bg);
			ui_rect_stroke(px, py, pw, ph, 14.0f, 1.0f + ht,
				ui_lerp_argb(A.cfg.winter ? 0x24BAE6FDu : 0x16FFFFFFu, UIM_FOCUS, ht));

			const float cs = 50.0f;
			const float cov_x = px + 10.0f;
			const float cov_y = py + (ph - cs) * 0.5f;
			const XsdkTexture *const ctex = pl->cover_uri[0] ? cover_find(pl->cover_uri) : NULL;
			if (ctex) {
				draw_cover_art(cov_x, cov_y, cs, 9.0f, ctex, focused ? 0x48FFFFFFu : 0x22FFFFFFu);
			} else {
				if (home_pl_tab == YM_PL_NEWYEAR) {
					ui_grad_4(cov_x, cov_y, cs, cs, 9.0f, 0xFF0EA5E9u, 0xFF38BDF8u, 0xFF1D4ED8u, 0xFF0369A1u);
					draw_snowflake_mark(cov_x + cs * 0.5f, cov_y + cs * 0.5f, cs * 0.22f, 0xFFFFFFFFu);
				} else {
					if (home_pl_tab == YM_PL_PERSONAL)
						ui_grad_4(cov_x, cov_y, cs, cs, 9.0f, 0xFF8B5CF6u, 0xFFEC4899u, 0xFFF59E0Bu, 0xFF6366F1u);
					else if (home_pl_tab == YM_PL_EDITORIAL)
						ui_grad_4(cov_x, cov_y, cs, cs, 9.0f, 0xFF3B82F6u, 0xFF6366F1u, 0xFF06B6D4u, 0xFF4F46E5u);
					else
						ui_grad_4(cov_x, cov_y, cs, cs, 9.0f, 0xFFEC4899u, 0xFFF43F5Eu, 0xFF9333EAu, 0xFFFB7185u);
					ui_icon(home_pl_tab == YM_PL_PERSONAL ? UI_ICON_SPARK : UI_ICON_MUSIC_NAV, cov_x + 15.0f,
						cov_y + 15.0f, 20.0f, 0xFFFFFFFFu);
				}
				ui_rect_stroke(cov_x, cov_y, cs, cs, 9.0f, 1.0f, 0x24FFFFFFu);
			}

			const float tx = cov_x + cs + 12.0f;
			const float right_pad = (focused ? 26.0f : 10.0f) + (pl->is_liked ? 18.0f : 0.0f);
			const float tmax = px + pw - tx - right_pad;
			ui_font_draw_ellipsis(UI_FONT_SM_B, tx, py + 15.0f, tmax, focused ? UIM_AMBER : UIM_TEXT, pl->title);
			char psub[128];
			if (pl->subtitle[0])
				snprintf(psub, sizeof psub, "%s", pl->subtitle);
			else if (pl->track_count > 0)
				snprintf(psub, sizeof psub, "%d %s", pl->track_count, ru_tracks_word(pl->track_count));
			else if (pl->owner_name[0])
				snprintf(psub, sizeof psub, "%s", pl->owner_name);
			else
				snprintf(psub, sizeof psub, "%s",
					home_pl_tab == YM_PL_NEWYEAR ? "Новогодняя подборка"
												 : (home_pl_tab == YM_PL_PERSONAL ? "Собрано для вас" : "Плейлист"));
			ui_font_draw_ellipsis(UI_FONT_XS, tx, py + 37.0f, tmax, focused ? 0xFFC0C0C8u : UIM_TEXT_SUB, psub);

			if (pl->is_liked)
				ui_icon(UI_ICON_HEART_FILL, px + pw - (focused ? 44.0f : 26.0f), py + (ph - 13.0f) * 0.5f, 13.0f,
					UIM_HEART);
			if (focused)
				ui_icon(UI_ICON_CHEVRON_R, px + pw - 25.0f, py + (ph - 15.0f) * 0.5f, 15.0f, UIM_TEXT);
		}
		if (intro_stag)
			ui_xform_pop();
		cur_y = strip_y + ph + 14.0f;
	} else {
		for (int i = 0; i < 3; i++)
			AN.home_pl[i] = 0.0f;
	}

	const float hdr_y = cur_y;
	const float strip_y = hdr_y + 18.0f;
	const float strip_space = bottom_lim - strip_y;
	if (has_artists && strip_space >= 52.0f) {
		if (intro_stag) {
			const float ae = anim_ease_out4(intro_prog(2.46f, 3.00f));
			ui_xform_push(0.0f, (1.0f - ae) * 18.0f, ae);
		}
		const int cnt = A.liked_artists.count;
		const int off = A.home_artist_off;
		const int shown = (cnt - off) < 3 ? (cnt - off) : 3;
		const int row_focused = !A.nav_focus && A.home_sel == 5;
		ui_font_draw(UI_FONT_XS, inner_x + 2.0f, hdr_y, row_focused ? UIM_AMBER : UIM_TEXT_DIM,
			"ИЗБРАННЫЕ ИСПОЛНИТЕЛИ");
		if (cnt > 3) {
			char ainfo[48];
			snprintf(ainfo, sizeof ainfo, "%s%d–%d из %d%s", off > 0 ? "← " : "", off + 1, off + shown,
				A.liked_artists_total > cnt ? A.liked_artists_total : cnt, off + shown < cnt ? " →" : "");
			text_right_at(UI_FONT_XS, inner_x + inner_w - 2.0f, hdr_y, row_focused ? UIM_TEXT_SUB : UIM_TEXT_DIM,
				ainfo);
		} else {
			char ainfo[48];
			snprintf(ainfo, sizeof ainfo, "%d %s", cnt, ru_artists_word(cnt));
			text_right_at(UI_FONT_XS, inner_x + inner_w - 2.0f, hdr_y, UIM_TEXT_DIM, ainfo);
		}

		const float pw = (inner_w - 14.0f * 2.0f) / 3.0f;
		const float ph = 60.0f;
		for (int i = 0; i < 3; i++) {
			if (i >= shown) {
				AN.home_artist[i] = 0.0f;
				continue;
			}
			const int aidx = off + i;
			const YmArtist *const ar = &A.liked_artists.items[aidx];
			const int focused = row_focused && A.home_artist_sel == aidx;
			AN.home_artist[i] = anim_damp(AN.home_artist[i], focused ? 1.0f : 0.0f, 16.0f, 0.005f);
			const float ht = AN.home_artist[i];
			const float px = inner_x + (float)i * (pw + 14.0f);
			const float py = strip_y - ht * 3.0f;
			if (ht > 0.02f)
				ui_quad(px + 2.0f, py + 4.0f, pw - 4.0f, ph, 14.0f, 10.0f,
					ui_with_alpha(0x00000000u, (uint32_t)(0x48 * ht)));
			const uint32_t bg = ui_lerp_argb(A.cfg.winter ? 0xFF132036u : 0xFF1A1A1Eu,
				A.cfg.winter ? 0xFF1C2E4Au : UIM_CARD_HI, ht);
			ui_quad(px, py, pw, ph, 14.0f, 0.0f, bg);
			ui_rect_stroke(px, py, pw, ph, 14.0f, 1.0f + ht,
				ui_lerp_argb(A.cfg.winter ? 0x24BAE6FDu : 0x12FFFFFFu, UIM_FOCUS, ht));

			const XsdkTexture *const av = ar->cover_uri[0] ? cover_find(ar->cover_uri) : NULL;
			draw_avatar_art(px + 10.0f, py + 10.0f, 40.0f, av, 1.0f, focused ? 0x48FFFFFFu : 0x22FFFFFFu);

			const float tx = px + 60.0f;
			const float tmax = pw - 106.0f;
			ui_font_draw_ellipsis(UI_FONT_SM_B, tx, py + 11.0f, tmax, focused ? UIM_AMBER : UIM_TEXT, ar->name);
			char asub[128];
			if (ar->genres[0])
				snprintf(asub, sizeof asub, "%s", ar->genres);
			else if (ar->track_count > 0)
				snprintf(asub, sizeof asub, "%d %s", ar->track_count, ru_tracks_word(ar->track_count));
			else
				snprintf(asub, sizeof asub, "Исполнитель");
			ui_font_draw_ellipsis(UI_FONT_XS, tx, py + 32.0f, tmax, focused ? 0xFFC0C0C8u : UIM_TEXT_SUB, asub);

			ui_icon(UI_ICON_HEART_FILL, px + pw - (focused ? 44.0f : 28.0f), py + (ph - 13.0f) * 0.5f, 13.0f,
				UIM_HEART);
			if (focused)
				ui_icon(UI_ICON_CHEVRON_R, px + pw - 26.0f, py + (ph - 15.0f) * 0.5f, 15.0f, UIM_TEXT);
		}
		if (intro_stag)
			ui_xform_pop();
	} else {
		for (int i = 0; i < 3; i++)
			AN.home_artist[i] = 0.0f;
		if (A.liked_artist_ids.valid && !has_pl && panel_bottom - (card_y + card_h) >= 68.0f) {
			text_centered_in(UI_FONT_XS, inner_x, inner_w, panel_bottom - 48.0f, UIM_TEXT_DIM,
				"Избранные исполнители появятся здесь — нажмите Y в поиске или на странице артиста");
		}
	}

	HintPair hints[5];
	int nh = 0;
	hints[nh++] = (HintPair){ "↑↓←→", "Выбор" };
	hints[nh++] = (HintPair){ "A", "Открыть" };
	if (!A.nav_focus && A.home_sel == 4 && has_pl) {
		hints[nh++] = (HintPair){ "X", "Все плейлисты" };
		const YmPlaylist *const hpl = &home_pl->items[A.home_pl_sel];
		if (!hpl->is_mine && hpl->uid[0] && hpl->kind[0])
			hints[nh++] = (HintPair){ "Y", hpl->is_liked ? "Убрать" : "Сохранить" };
	} else if (!A.nav_focus && A.home_sel == 5 && has_artists) {
		hints[nh++] = (HintPair){ "Y", "Убрать" };
	} else if (A.loaded || A.track_loading) {
		hints[nh++] = (HintPair){ "RT", "Исполнитель" };
	}
	draw_hint_row(panel_x, panel_w, panel_bottom - 20.0f, hints, nh);
	anim_panel_pop();

	ui_rect_stroke(panel_x, panel_y, panel_w, panel_h, 16.0f, 1.0f, panel_border_col());
	draw_winter_panel_trim(panel_x, panel_y, panel_w, 16.0f, 1, 1, 101u);
	draw_toast(panel_x, panel_y, panel_w);
	draw_player_bar(w, h);
}

// Shared track table renderer used by draw_list (search/charts/wave/likes/album) and draw_artist.
static void draw_track_table(const YmTrackList *list, int sel, int show_sel, float inner_x, float inner_w,
	float table_top, float list_bottom, int show_header, ListAnim *la, uint32_t tag)
{
	const float list_top = show_header ? (table_top + 28.0f) : table_top;
	const float pitch = (float)ROW_H;
	int rows = (int)((list_bottom - list_top) / pitch);
	if (rows < 1)
		rows = 1;
	if (rows > 10)
		rows = 10;

	anim_list_step(la, tag, list->count, sel, show_sel, rows, pitch);
	const float row_w = list->count > rows ? inner_w - 18.0f : inner_w;
	if (show_header) {
		ui_font_draw(UI_FONT_XS, inner_x + 22.0f, table_top + 4.0f, UIM_TEXT_DIM, "#");
		ui_font_draw(UI_FONT_XS, inner_x + 102.0f, table_top + 4.0f, UIM_TEXT_DIM, "НАЗВАНИЕ");
		ui_icon(UI_ICON_CLOCK, inner_x + row_w - 30.0f, table_top + 4.0f, 14.0f, UIM_TEXT_DIM);
		ui_quad(inner_x, table_top + 23.0f, row_w, 1.0f, 0.0f, 0.0f, UIM_DIVIDER);
	}

	const float rh = pitch - 2.0f;
	const float view_h = (float)rows * pitch;
	ui_clip_push((int32_t)inner_x - 8, (int32_t)list_top - 1, (int32_t)row_w + 16, (int32_t)view_h + 2);

	if (la->sel_a > 0.01f) {
		const float sy = list_top + la->sel_pos - la->scroll_y;
		ui_quad(inner_x - 6.0f, sy, row_w + 10.0f, rh, 10.0f, 0.0f,
			ui_with_alpha(A.cfg.winter ? 0x001A2C48u : UIM_CARD_HI, (uint32_t)(255.0f * la->sel_a)));
		ui_rect_stroke(inner_x - 6.0f, sy, row_w + 10.0f, rh, 10.0f, 1.0f,
			ui_with_alpha(A.cfg.winter ? 0x00BAE6FDu : 0x00FFFFFFu,
				(uint32_t)((A.cfg.winter ? 0x38 : 0x1A) * la->sel_a)));
		ui_quad(inner_x - 2.0f, sy + 13.0f, 3.0f, rh - 26.0f, 1.5f, 0.0f,
			ui_with_alpha(UIM_AMBER, (uint32_t)(255.0f * la->sel_a)));
	}

	int i0 = (int)(la->scroll_y / pitch) - 1;
	int i1 = i0 + rows + 2;
	if (i0 < 0)
		i0 = 0;
	if (i1 >= list->count)
		i1 = list->count - 1;
	const PlayerState ps = player_state();

	for (int idx = i0; idx <= i1; idx++) {
		const YmTrack *const t = &list->items[idx];
		const float ry = list_top + (float)idx * pitch - la->scroll_y;
		const int selected = show_sel && idx == sel;
		const int is_current = A.loaded && t->id[0] && strcmp(t->id, A.current.id) == 0;

		const float idx_cx = inner_x + 25.0f;
		const float idx_cy = ry + rh * 0.5f;
		if (is_current) {
			draw_mini_eq(idx_cx, idx_cy, ps == PLAYER_PLAYING);
		} else if (selected) {
			ui_icon(UI_ICON_PLAY, idx_cx - 6.0f, idx_cy - 7.0f, 14.0f, UIM_TEXT);
		} else {
			char num[12];
			snprintf(num, sizeof num, "%d", idx + 1);
			text_centered_in(UI_FONT_SM_B, inner_x + 6.0f, 38.0f, text_cy(UI_FONT_SM_B, ry, rh) - 0.5f,
				UIM_TEXT_DIM, num);
		}

		const float cov_x = inner_x + 50.0f;
		const float cov_y = ry + (rh - 40.0f) * 0.5f;
		const XsdkTexture *const tex = t->cover_uri[0] ? cover_find(t->cover_uri) : NULL;
		draw_cover_art(cov_x, cov_y, 40.0f, 6.0f, tex, tex ? 0x18FFFFFFu : 0u);

		const float text_x = cov_x + 52.0f;
		const float text_max_w = row_w - 236.0f;
		const uint32_t title_col = t->disliked ? 0x7AFFFFFFu : (is_current ? UIM_AMBER : UIM_TEXT);
		const uint32_t artist_col = t->disliked ? 0x52FFFFFFu : (selected ? 0xFFB8B8C0u : UIM_TEXT_SUB);
		draw_track_title(UI_FONT_MD, text_x, ry + 6.0f, text_max_w, title_col, t->title, t->explicit_content);
		ui_font_draw_ellipsis(UI_FONT_SM, text_x, ry + 26.0f, text_max_w, artist_col,
			t->artist[0] ? t->artist : "—");

		if (t->disliked) {
			draw_dislike_mark(inner_x + row_w - 85.0f, ry + rh * 0.5f, 7.5f, 0xCC9CA3AFu);
		} else if (t->liked || selected) {
			ui_icon(t->liked ? UI_ICON_HEART_FILL : UI_ICON_HEART, inner_x + row_w - 94.0f,
				ry + (rh - 18.0f) * 0.5f, 18.0f, t->liked ? UIM_HEART : UIM_TEXT_DIM);
		}

		char dur[16];
		if (t->duration_ms > 0)
			format_ms(t->duration_ms, dur, sizeof dur);
		else
			snprintf(dur, sizeof dur, "—");
		text_right_at(UI_FONT_SM_B, inner_x + row_w - 14.0f, text_cy(UI_FONT_SM_B, ry, rh) - 0.5f,
			selected ? UIM_TEXT_SUB : UIM_TEXT_DIM, dur);
	}
	ui_clip_pop();

	if (list->count > rows) {
		const float sb_x = inner_x + inner_w - 2.0f;
		const float sb_h = view_h - 4.0f;
		const float thumb_h = fmaxf(32.0f, sb_h * (float)rows / (float)list->count);
		const float max_scroll = (float)(list->count - rows) * pitch;
		const float frac = max_scroll > 0.0f ? fmaxf(0.0f, fminf(1.0f, la->scroll_y / max_scroll)) : 0.0f;
		const float thumb_y = list_top + (sb_h - thumb_h) * frac;
		ui_quad(sb_x, list_top, 4.0f, sb_h, 2.0f, 0.0f, 0xFF222226u);
		ui_quad(sb_x, thumb_y, 4.0f, thumb_h, 2.0f, 0.0f, 0xFF56565Fu);
	}
}

static uint32_t adaptive_wash_top(uint32_t accent, int has_accent, uint32_t fallback)
{
	if (!A.cfg.adaptive_palette || !has_accent)
		return fallback;
	uint32_t r = ((accent >> 16) & 0xFFu) * 3u;
	uint32_t g = ((accent >> 8) & 0xFFu) * 3u;
	uint32_t b = (accent & 0xFFu) * 3u;
	if (r > 235u) r = 235u;
	if (g > 235u) g = 235u;
	if (b > 235u) b = 235u;
	return ui_argb(0x4Cu, r, g, b);
}

static void draw_artist_meta_line(const YmArtist *ar, char *out, size_t cap)
{
	out[0] = '\0';
	size_t used = 0;
	if (ar->genres[0]) {
		const int n = snprintf(out + used, cap - used, "%s", ar->genres);
		if (n > 0)
			used += (size_t)n < cap - used ? (size_t)n : (cap - used - 1);
	}
	if (ar->track_count > 0 && used + 1 < cap) {
		const int n = snprintf(out + used, cap - used, "%s%d %s", used ? " · " : "", ar->track_count,
			ru_tracks_word(ar->track_count));
		if (n > 0)
			used += (size_t)n < cap - used ? (size_t)n : (cap - used - 1);
	}
	if (ar->album_count > 0 && used + 1 < cap) {
		const int n = snprintf(out + used, cap - used, "%s%d %s", used ? " · " : "", ar->album_count,
			ru_albums_word(ar->album_count));
		if (n > 0)
			used += (size_t)n < cap - used ? (size_t)n : (cap - used - 1);
	}
	if (ar->listeners > 0 && used + 1 < cap) {
		char lst[64];
		format_listeners(ar->listeners, lst, sizeof lst);
		snprintf(out + used, cap - used, "%s%s", used ? " · " : "", lst);
	}
}

static void draw_artist_search_rows(float inner_x, float inner_w, float list_top, float list_bottom)
{
	const float pitch = 58.0f;
	int rows = (int)((list_bottom - list_top) / pitch);
	if (rows < 1)
		rows = 1;
	if (rows > 9)
		rows = 9;
	const int count = A.search_artists.count;
	const int show_sel = !A.nav_focus && !A.search_tab_focus;
	anim_list_step(&AN.artist_list, 0xA0000000u ^ anim_str_hash(A.search_artists_q), count, A.artist_sel, show_sel,
		rows, pitch);

	const float row_w = count > rows ? inner_w - 18.0f : inner_w;
	const float rh = pitch - 4.0f;
	const float view_h = (float)rows * pitch;
	ui_clip_push((int32_t)inner_x - 8, (int32_t)list_top - 1, (int32_t)row_w + 16, (int32_t)view_h + 2);

	if (AN.artist_list.sel_a > 0.01f) {
		const float sy = list_top + AN.artist_list.sel_pos - AN.artist_list.scroll_y;
		ui_quad(inner_x - 6.0f, sy, row_w + 10.0f, rh, 10.0f, 0.0f,
			ui_with_alpha(A.cfg.winter ? 0x001A2C48u : UIM_CARD_HI, (uint32_t)(255.0f * AN.artist_list.sel_a)));
		ui_rect_stroke(inner_x - 6.0f, sy, row_w + 10.0f, rh, 10.0f, 1.0f,
			ui_with_alpha(A.cfg.winter ? 0x00BAE6FDu : 0x00FFFFFFu,
				(uint32_t)((A.cfg.winter ? 0x38 : 0x1A) * AN.artist_list.sel_a)));
		ui_quad(inner_x - 2.0f, sy + 13.0f, 3.0f, rh - 26.0f, 1.5f, 0.0f,
			ui_with_alpha(UIM_AMBER, (uint32_t)(255.0f * AN.artist_list.sel_a)));
	}

	int i0 = (int)(AN.artist_list.scroll_y / pitch) - 1;
	int i1 = i0 + rows + 2;
	if (i0 < 0)
		i0 = 0;
	if (i1 >= count)
		i1 = count - 1;

	for (int idx = i0; idx <= i1; idx++) {
		const YmArtist *const ar = &A.search_artists.items[idx];
		const float ry = list_top + (float)idx * pitch - AN.artist_list.scroll_y;
		const int selected = show_sel && idx == A.artist_sel;

		const float av_s = 42.0f;
		const float av_x = inner_x + 10.0f;
		const float av_y = ry + (rh - av_s) * 0.5f;
		const XsdkTexture *const tex = ar->cover_uri[0] ? cover_find(ar->cover_uri) : NULL;
		draw_avatar_art(av_x, av_y, av_s, tex, 1.0f, 0x22FFFFFFu);

		const float tx = av_x + av_s + 16.0f;
		const float max_w = row_w - 152.0f;
		char meta[256];
		draw_artist_meta_line(ar, meta, sizeof meta);
		if (meta[0]) {
			ui_font_draw_ellipsis(UI_FONT_MD, tx, ry + 8.0f, max_w, selected ? UIM_AMBER : UIM_TEXT, ar->name);
			ui_font_draw_ellipsis(UI_FONT_SM, tx, ry + 29.0f, max_w, selected ? 0xFFB8B8C0u : UIM_TEXT_SUB, meta);
		} else {
			ui_font_draw_ellipsis(UI_FONT_MD, tx, text_cy(UI_FONT_MD, ry, rh) - 0.5f, max_w,
				selected ? UIM_AMBER : UIM_TEXT, ar->name);
		}

		const int ar_liked = liked_artists_has(ar->id);
		if (ar_liked || selected) {
			ui_icon(ar_liked ? UI_ICON_HEART_FILL : UI_ICON_HEART, inner_x + row_w - 64.0f,
				ry + (rh - 18.0f) * 0.5f, 18.0f, ar_liked ? UIM_HEART : UIM_TEXT_DIM);
		}
		ui_icon(UI_ICON_CHEVRON_R, inner_x + row_w - 30.0f, ry + (rh - 18.0f) * 0.5f, 18.0f,
			selected ? UIM_AMBER : UIM_TEXT_DIM);
	}
	ui_clip_pop();

	if (count > rows) {
		const float sb_x = inner_x + inner_w - 2.0f;
		const float sb_h = view_h - 4.0f;
		const float thumb_h = fmaxf(32.0f, sb_h * (float)rows / (float)count);
		const float max_scroll = (float)(count - rows) * pitch;
		const float frac = max_scroll > 0.0f ? fmaxf(0.0f, fminf(1.0f, AN.artist_list.scroll_y / max_scroll)) : 0.0f;
		const float thumb_y = list_top + (sb_h - thumb_h) * frac;
		ui_quad(sb_x, list_top, 4.0f, sb_h, 2.0f, 0.0f, 0xFF222226u);
		ui_quad(sb_x, thumb_y, 4.0f, thumb_h, 2.0f, 0.0f, 0xFF56565Fu);
	}
}

static void draw_list(uint32_t w, uint32_t h)
{
	const float fw = (float)w;
	const float fh = (float)h;
	const float panel_x = (float)SIDEBAR_W;
	const float panel_y = (float)SHELL_PAD;
	const float panel_w = fw - panel_x - (float)SHELL_PAD;
	const float panel_bottom = ui_panel_bottom(h);
	const float panel_h = panel_bottom - panel_y;
	const int is_album = A.screen == SCR_ALBUM;
	const int is_playlist = A.screen == SCR_PLAYLIST;
	const int is_artist_search = A.screen == SCR_SEARCH && A.search_tab == 1;

	uint32_t alb_acc_top = 0, alb_acc_bot = 0;
	const XsdkTexture *const alb_tex = (is_album && A.album_meta.cover_uri[0])
		? cover_find_hd(A.album_meta.cover_uri, &alb_acc_top, &alb_acc_bot)
		: ((is_playlist && A.playlist_meta.cover_uri[0])
				? cover_find_hd(A.playlist_meta.cover_uri, &alb_acc_top, &alb_acc_bot)
				: NULL);

	draw_shell_bg(fw, fh);
	draw_sidebar(panel_bottom);

	ui_grad_v(panel_x, panel_y, panel_w, panel_h, 16.0f, panel_bg_top(), panel_bg_bot());
	if (A.cfg.winter)
		draw_winter_snow_layer(panel_x + 2.0f, panel_y + 2.0f, panel_w - 4.0f, panel_h - 4.0f,
			winter_flake_count(1), 0.34f, 0.80f, 0.68f, 250u, 0);

	// Soft Yandex-Music-style ambient header gradient wash (smoothly morphing).
	uint32_t wash_target = A.screen == SCR_CHARTS ? 0x42D97706u
		: (A.screen == SCR_WAVE ? 0x46E11D74u : (A.screen == SCR_LIKES ? 0x48DB2777u : 0x344F46E5u));
	if (is_album || is_playlist) {
		const uint32_t pl_fb = A.playlist_meta.category == YM_PL_NEWYEAR ? 0x460EA5E9u : 0x408B5CF6u;
		wash_target = adaptive_wash_top(alb_acc_top, alb_tex != NULL, is_playlist ? pl_fb : 0x3A3B82F6u);
	}
	if (!AN.list_wash_init) {
		AN.list_wash_init = 1;
		AN.list_wash = wash_target;
	} else {
		AN.list_wash = anim_damp_argb(AN.list_wash, wash_target, 7.5f);
	}
	ui_grad_v(panel_x, panel_y, panel_w, 196.0f, 16.0f, AN.list_wash, A.cfg.winter ? 0x000A111Fu : 0x00141414u);
	anim_panel_push(panel_x, panel_y, panel_w, panel_h);

	const float inner_x = panel_x + 28.0f;
	const float inner_w = panel_w - 56.0f;
	float table_top = panel_y + 162.0f;

	if (A.screen == SCR_SEARCH) {
		// Pill search input + segmented category switch ("Треки" | "Исполнители") on the right.
		const float seg_w = 278.0f;
		const float seg_h = 42.0f;
		const float sx = inner_x;
		const float sy = panel_y + 24.0f;
		const float sh = 48.0f;
		const float max_sw = inner_w - seg_w - 18.0f;
		const float sw = max_sw < 660.0f ? max_sw : 660.0f;
		ui_quad(sx, sy, sw, sh, 24.0f, 0.0f, A.cfg.winter ? 0xFF132238u : 0xFF202026u);
		ui_rect_stroke(sx, sy, sw, sh, 24.0f, 1.5f,
			A.query[0] ? (A.cfg.winter ? 0x34BAE6FDu : 0x2CFFFFFFu) : 0x55FED42Bu);
		ui_icon(UI_ICON_SEARCH, sx + 18.0f, sy + 14.0f, 20.0f, UIM_TEXT_SUB);
		const char *placeholder = is_artist_search ? "Имя исполнителя или группы…" : "Название трека или исполнитель…";
		if (A.query[0])
			ui_font_draw_ellipsis(UI_FONT_MD, sx + 48.0f, text_cy(UI_FONT_MD, sy, sh) - 0.5f, sw - 176.0f,
				UIM_TEXT, A.query);
		else
			ui_font_draw_ellipsis(UI_FONT_MD, sx + 48.0f, text_cy(UI_FONT_MD, sy, sh) - 0.5f, sw - 176.0f,
				UIM_TEXT_DIM, placeholder);

		const float chip_w = 108.0f;
		const float chip_h = 34.0f;
		const float chip_x = sx + sw - chip_w - 7.0f;
		const float chip_y = sy + 7.0f;
		ui_quad(chip_x, chip_y, chip_w, chip_h, 17.0f, 0.0f, UIM_AMBER);
		draw_inline_cap(chip_x + 11.0f, chip_y + chip_h * 0.5f, "X", 1);
		ui_font_draw(UI_FONT_SM_B, chip_x + 38.0f, text_cy(UI_FONT_SM_B, chip_y, chip_h) - 0.5f,
			UIM_TEXT_DARK, "Ввести");

		// Segmented category switcher: [LS] | Треки | Исполнители
		const float seg_x = inner_x + inner_w - seg_w;
		const float seg_y = sy + (sh - seg_h) * 0.5f;
		ui_quad(seg_x, seg_y, seg_w, seg_h, seg_h * 0.5f, 0.0f, A.cfg.winter ? 0xFF101D30u : 0xFF1B1B20u);
		const int stab_hi = A.search_tab_focus && !A.nav_focus;
		ui_rect_stroke(seg_x, seg_y, seg_w, seg_h, seg_h * 0.5f, stab_hi ? 1.8f : 1.0f,
			stab_hi ? UIM_AMBER : (A.cfg.winter ? 0x30BAE6FDu : 0x22FFFFFFu));
		const float cap_w = draw_inline_cap(seg_x + 8.0f, seg_y + seg_h * 0.5f, "LS", 0);
		const float tabs_x = seg_x + 12.0f + cap_w;
		const float tabs_w = seg_w - (tabs_x - seg_x) - 4.0f;
		const float t0_w = tabs_w * 0.41f;
		const float t1_w = tabs_w - t0_w;
		const float th = seg_h - 8.0f;
		const float ty = seg_y + 4.0f;
		const float tgt_px = A.search_tab == 0 ? tabs_x : (tabs_x + t0_w);
		const float tgt_pw = A.search_tab == 0 ? t0_w : t1_w;
		if (!AN.stab_pill_init) {
			AN.stab_pill_init = 1;
			AN.stab_pill_x = tgt_px;
			AN.stab_pill_xv = 0.0f;
			AN.stab_pill_w = tgt_pw;
			AN.stab_pill_wv = 0.0f;
			AN.stab_blend = A.search_tab == 1 ? 1.0f : 0.0f;
		} else {
			anim_spring(&AN.stab_pill_x, &AN.stab_pill_xv, tgt_px, 0.062f, 0.15f);
			anim_spring(&AN.stab_pill_w, &AN.stab_pill_wv, tgt_pw, 0.062f, 0.15f);
			AN.stab_blend = anim_damp(AN.stab_blend, A.search_tab == 1 ? 1.0f : 0.0f, 16.0f, 0.005f);
		}
		ui_quad(AN.stab_pill_x, ty, AN.stab_pill_w, th, th * 0.5f, 0.0f, UIM_AMBER);
		text_centered_in(UI_FONT_SM_B, tabs_x, t0_w, text_cy(UI_FONT_SM_B, ty, th) - 0.5f,
			ui_lerp_argb(UIM_TEXT_DARK, UIM_TEXT_SUB, AN.stab_blend), "Треки");
		text_centered_in(UI_FONT_SM_B, tabs_x + t0_w, t1_w, text_cy(UI_FONT_SM_B, ty, th) - 0.5f,
			ui_lerp_argb(UIM_TEXT_SUB, UIM_TEXT_DARK, AN.stab_blend), "Исполнители");

		char sub[320];
		if (is_artist_search) {
			if (A.query[0] && A.search_artists.count > 0)
				snprintf(sub, sizeof sub, "Исполнители · %d %s", A.search_artists.count,
					ru_artists_word(A.search_artists.count));
			else if (A.query[0])
				snprintf(sub, sizeof sub, "Поиск исполнителей по запросу «%s»", A.query);
			else
				snprintf(sub, sizeof sub, "Нажмите X или A для ввода · LS или ↑ переключает категорию");
		} else {
			if (A.query[0] && A.list.count > 0)
				snprintf(sub, sizeof sub, "Треки · %d %s", A.list.count, ru_tracks_word(A.list.count));
			else if (A.query[0])
				snprintf(sub, sizeof sub, "Поиск треков по запросу «%s»", A.query);
			else
				snprintf(sub, sizeof sub, "Нажмите X или A для ввода · LS или ↑ переключает категорию");
		}
		ui_font_draw_ellipsis(UI_FONT_SM, inner_x + 4.0f, sy + 58.0f, inner_w - 8.0f, UIM_TEXT_SUB, sub);
		table_top = panel_y + 110.0f;
	} else {
		// Editorial playlist/station/album hero header (artwork flush with bottom of action pills).
		const float art_x = inner_x;
		const float art_y = panel_y + 24.0f;
		const float art_s = 116.0f;
		if (is_album || is_playlist) {
			if (is_playlist && !alb_tex) {
				if (A.playlist_meta.category == YM_PL_NEWYEAR) {
					ui_grad_4(art_x, art_y, art_s, art_s, 14.0f, 0xFF0EA5E9u, 0xFF38BDF8u, 0xFF1D4ED8u, 0xFF0369A1u);
					draw_snowflake_mark(art_x + art_s * 0.5f, art_y + art_s * 0.5f, 22.0f, 0xFFFFFFFFu);
				} else {
					ui_grad_4(art_x, art_y, art_s, art_s, 14.0f, 0xFF6366F1u, 0xFF8B5CF6u, 0xFFEC4899u, 0xFF3B82F6u);
					ui_icon(UI_ICON_MUSIC_NAV, art_x + 34.0f, art_y + 34.0f, 48.0f, 0xFFFFFFFFu);
				}
			} else {
				draw_cover_art(art_x, art_y, art_s, 14.0f, alb_tex, 0u);
			}
		} else if (A.screen == SCR_WAVE) {
			ui_quad(art_x, art_y, art_s, art_s, 16.0f, 0.0f, 0xFF0E0C12u);
			ui_clip_push((int32_t)art_x + 4, (int32_t)art_y + 4, (int32_t)art_s - 8, (int32_t)art_s - 8);
			draw_wave_aura(art_x + art_s * 0.5f, art_y + art_s * 0.5f, 0.28f, 1);
			ui_clip_pop();
			ui_icon(UI_ICON_WAVE, art_x + 36.0f, art_y + 36.0f, 44.0f, 0xFFFFFFFFu);
		} else if (A.screen == SCR_LIKES) {
			ui_grad_4(art_x, art_y, art_s, art_s, 16.0f, 0xFFFB7185u, 0xFFEC4899u, 0xFF9333EAu, 0xFFF43F5Eu);
			ui_icon(UI_ICON_HEART_FILL, art_x + 32.0f, art_y + 32.0f, 52.0f, 0xFFFFFFFFu);
		} else {
			ui_grad_4(art_x, art_y, art_s, art_s, 16.0f, 0xFFFED42Bu, 0xFFFF8C24u, 0xFFE11D48u, 0xFFFF4D4Du);
			ui_icon(UI_ICON_CHART, art_x + 32.0f, art_y + 32.0f, 52.0f, 0xFFFFFFFFu);
		}
		ui_rect_stroke(art_x, art_y, art_s, art_s, (is_album || is_playlist) ? 14.0f : 16.0f, 1.0f, 0x26FFFFFFu);

		const float tx = art_x + art_s + 22.0f;
		const float tmax = inner_x + inner_w - tx;
		const char *eyebrow = is_album ? album_type_label(A.album_meta.type, 1)
			: (is_playlist ? (A.playlist_meta.category == YM_PL_PERSONAL
									   ? "ПЕРСОНАЛЬНЫЙ ПЛЕЙЛИСТ"
									   : (A.playlist_meta.category == YM_PL_NEWYEAR
												   ? "ПЛЕЙЛИСТ · НОВЫЙ ГОД"
												   : (A.playlist_meta.is_mine ? "МОЙ ПЛЕЙЛИСТ" : "ПЛЕЙЛИСТ · ПОДБОРКА")))
						   : (A.screen == SCR_CHARTS ? "ПЛЕЙЛИСТ · ЧАРТ"
													 : (A.screen == SCR_LIKES ? "КОЛЛЕКЦИЯ · ПЛЕЙЛИСТ"
																			  : "ПЕРСОНАЛЬНЫЙ ПОТОК")));
		const char *title = is_album
			? (A.album_meta.title[0] ? A.album_meta.title : (A.album_want_title[0] ? A.album_want_title : "Альбом"))
			: (is_playlist ? (A.playlist_meta.title[0] ? A.playlist_meta.title
													   : (A.pl_want_title[0] ? A.pl_want_title : "Плейлист"))
						   : (A.screen == SCR_CHARTS ? "Чарт Яндекс Музыки"
													 : (A.screen == SCR_LIKES ? "Мне нравится" : "Моя волна")));
		char sub[320];
		if (is_album) {
			sub[0] = '\0';
			size_t u = 0;
			if (A.album_meta.artist[0]) {
				const int n = snprintf(sub + u, sizeof sub - u, "%s", A.album_meta.artist);
				if (n > 0) u += (size_t)n < sizeof sub - u ? (size_t)n : (sizeof sub - u - 1);
			}
			if (A.album_meta.year > 0 && u + 1 < sizeof sub) {
				const int n = snprintf(sub + u, sizeof sub - u, "%s%d", u ? " · " : "", A.album_meta.year);
				if (n > 0) u += (size_t)n < sizeof sub - u ? (size_t)n : (sizeof sub - u - 1);
			}
			const int tc = A.album_tracks.count > 0 ? A.album_tracks.count : A.album_meta.track_count;
			if (tc > 0 && u + 1 < sizeof sub) {
				const int n = snprintf(sub + u, sizeof sub - u, "%s%d %s", u ? " · " : "", tc, ru_tracks_word(tc));
				if (n > 0) u += (size_t)n < sizeof sub - u ? (size_t)n : (sizeof sub - u - 1);
			}
			if (A.album_meta.genre[0] && u + 1 < sizeof sub)
				snprintf(sub + u, sizeof sub - u, "%s%s", u ? " · " : "", A.album_meta.genre);
			if (!sub[0])
				snprintf(sub, sizeof sub, "Релиз Яндекс Музыки");
		} else if (is_playlist) {
			const int tc = A.playlist_meta.track_count > A.playlist_tracks.count ? A.playlist_meta.track_count
																				 : A.playlist_tracks.count;
			const char *desc = A.playlist_meta.subtitle[0] ? A.playlist_meta.subtitle : A.playlist_meta.owner_name;
			if (desc && desc[0] && tc > 0)
				snprintf(sub, sizeof sub, "%s · %d %s", desc, tc, ru_tracks_word(tc));
			else if (desc && desc[0])
				snprintf(sub, sizeof sub, "%s", desc);
			else if (tc > 0)
				snprintf(sub, sizeof sub, "%d %s", tc, ru_tracks_word(tc));
			else
				snprintf(sub, sizeof sub, "Плейлист Яндекс Музыки");
		} else if (A.screen == SCR_CHARTS) {
			if (A.list.count > 0)
				snprintf(sub, sizeof sub, "Популярные треки прямо сейчас · %d %s", A.list.count,
					ru_tracks_word(A.list.count));
			else
				snprintf(sub, sizeof sub, "Популярные треки прямо сейчас");
		} else if (A.screen == SCR_LIKES) {
			if (A.likes_total > A.list.count && A.list.count > 0)
				snprintf(sub, sizeof sub, "Последние %d из %d %s · синхронизировано с аккаунтом", A.list.count,
					A.likes_total, ru_tracks_word(A.likes_total));
			else if (A.list.count > 0)
				snprintf(sub, sizeof sub, "Любимые треки · %d %s", A.list.count, ru_tracks_word(A.list.count));
			else
				snprintf(sub, sizeof sub, "Треки, отмеченные кнопкой Y или на других устройствах");
		} else {
			if (A.list.count > 0)
				snprintf(sub, sizeof sub, "Бесконечные рекомендации · %d %s в очереди", A.list.count,
					ru_tracks_word(A.list.count));
			else
				snprintf(sub, sizeof sub, "Бесконечные рекомендации под ваш вкус");
		}
		ui_font_draw(UI_FONT_XS, tx, art_y + 2.0f, 0xB8FFFFFFu, eyebrow);
		ui_font_draw_ellipsis(UI_FONT_XL, tx, art_y + 18.0f, tmax, UIM_TEXT, title);
		ui_font_draw_ellipsis(UI_FONT_SM, tx, art_y + 62.0f, tmax, UIM_TEXT_SUB, sub);

		// Action pills: signature yellow "Слушать" + translucent secondary pill with inline keycap badges.
		const float py = art_y + 84.0f;
		const float p1_w = 148.0f;
		ui_quad(tx, py, p1_w, 32.0f, 16.0f, 0.0f, UIM_AMBER);
		draw_inline_cap(tx + 8.0f, py + 16.0f, "A", 1);
		ui_icon(UI_ICON_PLAY, tx + 35.0f, py + 9.0f, 14.0f, UIM_TEXT_DARK);
		ui_font_draw(UI_FONT_SM_B, tx + 55.0f, text_cy(UI_FONT_SM_B, py, 32.0f) - 0.5f, UIM_TEXT_DARK, "Слушать");

		const char *act2 = A.screen == SCR_WAVE ? "Новая партия" : "Обновить";
		float a2w = 0.0f;
		ui_font_measure(UI_FONT_SM_B, act2, &a2w, NULL);
		const float p2_x = tx + p1_w + 10.0f;
		const float p2_w = a2w + 68.0f;
		ui_quad(p2_x, py, p2_w, 32.0f, 16.0f, 0.0f, UIM_GLASS);
		ui_rect_stroke(p2_x, py, p2_w, 32.0f, 16.0f, 1.0f, 0x24FFFFFFu);
		draw_inline_cap(p2_x + 8.0f, py + 16.0f, "X", 0);
		ui_icon(UI_ICON_REFRESH, p2_x + 35.0f, py + 9.0f, 14.0f, UIM_TEXT);
		ui_font_draw(UI_FONT_SM_B, p2_x + 54.0f, text_cy(UI_FONT_SM_B, py, 32.0f) - 0.5f, UIM_TEXT, act2);

		if (is_playlist && !A.playlist_meta.is_mine && A.playlist_meta.uid[0] && A.playlist_meta.kind[0]) {
			const char *act3 = A.playlist_meta.is_liked ? "В избранном" : "Сохранить";
			float a3w = 0.0f;
			ui_font_measure(UI_FONT_SM_B, act3, &a3w, NULL);
			const float p3_x = p2_x + p2_w + 10.0f;
			const float p3_w = a3w + 72.0f;
			ui_quad(p3_x, py, p3_w, 32.0f, 16.0f, 0.0f, A.playlist_meta.is_liked ? 0x36F43F5Eu : UIM_GLASS);
			ui_rect_stroke(p3_x, py, p3_w, 32.0f, 16.0f, 1.0f,
				A.playlist_meta.is_liked ? 0x66FB7185u : 0x24FFFFFFu);
			draw_inline_cap(p3_x + 8.0f, py + 16.0f, "LS", 0);
			ui_icon(A.playlist_meta.is_liked ? UI_ICON_HEART_FILL : UI_ICON_HEART, p3_x + 39.0f, py + 9.0f, 14.0f,
				A.playlist_meta.is_liked ? UIM_HEART : UIM_TEXT);
			ui_font_draw(UI_FONT_SM_B, p3_x + 58.0f, text_cy(UI_FONT_SM_B, py, 32.0f) - 0.5f, UIM_TEXT, act3);
		}

		table_top = panel_y + 160.0f;
	}

	const float list_bottom = panel_bottom - 36.0f;
	const YmTrackList *const active_list = is_album ? &A.album_tracks
													: (is_playlist ? &A.playlist_tracks : &A.list);
	const int active_sel = is_album ? A.album_sel : (is_playlist ? A.playlist_sel : A.sel);

	const float tab_e = (A.screen == SCR_SEARCH && AN.stab_t < 0.999f) ? anim_ease_out(AN.stab_t) : 1.0f;
	ui_xform_push((1.0f - tab_e) * 14.0f * AN.stab_dir, 0.0f, 0.25f + 0.75f * tab_e);
	if (is_artist_search && A.search_artists.count > 0) {
		draw_artist_search_rows(inner_x, inner_w, table_top + 4.0f, list_bottom);
	} else if (!is_artist_search && active_list->count > 0) {
		const int show_sel = !A.nav_focus && !(A.screen == SCR_SEARCH && A.search_tab_focus);
		const uint32_t ltag = is_album ? (0x20000000u ^ anim_str_hash(A.album_want_id))
			: (is_playlist ? (0x30000000u ^ anim_str_hash(A.pl_want_key))
						   : (A.screen == SCR_SEARCH ? (0x10000000u ^ anim_str_hash(A.search_tracks_q))
													 : (uint32_t)A.screen));
		draw_track_table(active_list, active_sel, show_sel, inner_x, inner_w, table_top, list_bottom, 1,
			&AN.track_list, ltag);
	} else {
		const float mid = panel_x + panel_w * 0.5f;
		const float cy = (table_top + list_bottom) * 0.5f - 28.0f;
		const JobKind ak = worker_active_kind();
		const int list_loading =
			(A.screen == SCR_CHARTS && (ak == JOB_CHARTS || A.pending_act == PEND_CHARTS)) ||
			(A.screen == SCR_LIKES && (ak == JOB_LIKES || ak == JOB_LIKES_BG || A.pending_act == PEND_LIKES)) ||
			(A.screen == SCR_WAVE && (ak == JOB_WAVE || A.pending_act == PEND_WAVE)) ||
			(A.screen == SCR_SEARCH && !is_artist_search && (ak == JOB_SEARCH || A.pending_act == PEND_SEARCH)) ||
			(A.screen == SCR_SEARCH && is_artist_search &&
				(ak == JOB_SEARCH_ARTISTS || A.pending_act == PEND_SEARCH_ARTISTS)) ||
			(is_album && (ak == JOB_ALBUM || A.pending_act == PEND_ALBUM)) ||
			(is_playlist && (ak == JOB_PLAYLIST || A.pending_act == PEND_PLAYLIST));
		ui_quad(mid - 32.0f, cy - 32.0f, 64.0f, 64.0f, 32.0f, 0.0f, 0xFF1E1E23u);
		ui_rect_stroke(mid - 32.0f, cy - 32.0f, 64.0f, 64.0f, 32.0f, 1.0f, UIM_BORDER);
		const UiIconId eico = A.screen == SCR_SEARCH ? UI_ICON_SEARCH
			: (A.screen == SCR_WAVE ? UI_ICON_WAVE
									: (A.screen == SCR_LIKES ? UI_ICON_HEART
															 : (is_playlist ? UI_ICON_MUSIC_NAV
																			: (is_album ? UI_ICON_NOTE : UI_ICON_CHART))));
		ui_icon(eico, mid - 14.0f, cy - 14.0f, 28.0f, list_loading ? UIM_AMBER : UIM_TEXT_DIM);

		if (list_loading) {
			char line[64];
			const char *what = A.screen == SCR_CHARTS ? "Загружаем чарт"
				: (A.screen == SCR_LIKES ? "Загружаем любимое"
										 : (A.screen == SCR_WAVE ? "Настраиваем Мою волну"
																 : (is_album ? "Загружаем альбом"
																			 : (is_playlist ? "Загружаем плейлист"
																							: (is_artist_search
																									? "Ищем исполнителей"
																									: "Ищем треки")))));
			snprintf(line, sizeof line, "%s%s", what, animated_dots());
			text_centered_in(UI_FONT_LG, panel_x, panel_w, cy + 48.0f, UIM_TEXT, line);
		} else if (A.screen == SCR_SEARCH && A.query[0]) {
			text_centered_in(UI_FONT_LG, panel_x, panel_w, cy + 48.0f, UIM_TEXT, "Ничего не найдено");
			text_centered_in(UI_FONT_SM, panel_x, panel_w, cy + 80.0f, UIM_TEXT_SUB,
				"Проверьте написание, смените категорию (LS) или запрос");
		} else if (A.screen == SCR_SEARCH) {
			text_centered_in(UI_FONT_LG, panel_x, panel_w, cy + 48.0f, UIM_TEXT,
				is_artist_search ? "Найдите исполнителя" : "Найдите любимую музыку");
			text_centered_in(UI_FONT_SM, panel_x, panel_w, cy + 80.0f, UIM_TEXT_SUB,
				is_artist_search ? "Введите имя артиста или название группы"
								 : "Введите название трека или имя исполнителя");
			const float bx = mid - 100.0f;
			const float by = cy + 118.0f;
			ui_quad(bx, by, 200.0f, 40.0f, 20.0f, 0.0f, UIM_AMBER);
			draw_inline_cap(bx + 32.0f, by + 20.0f, "X", 1);
			ui_font_draw(UI_FONT_SM_B, bx + 60.0f, text_cy(UI_FONT_SM_B, by, 40.0f) - 0.5f,
				UIM_TEXT_DARK, "Открыть поиск");
		} else {
			text_centered_in(UI_FONT_LG, panel_x, panel_w, cy + 48.0f, UIM_TEXT, "Пока здесь пусто");
			text_centered_in(UI_FONT_SM, panel_x, panel_w, cy + 80.0f, UIM_TEXT_SUB,
				"Нажмите X, чтобы обновить раздел");
		}
	}

	ui_xform_pop();
	if (is_artist_search) {
		const HintPair hints[] = {
			{ "←", "Меню" },
			{ "A", "Открыть" },
			{ "Y", "Нравится" },
			{ "LS", "Треки" },
			{ "X", "Поиск" },
			{ "B", "Главная" },
		};
		draw_hint_row(panel_x, panel_w, panel_bottom - 18.0f, hints, 6);
	} else {
		const char *x_lbl = A.screen == SCR_SEARCH ? "Поиск" : (A.screen == SCR_WAVE ? "Ещё волна" : "Обновить");
		const char *b_lbl = ((is_album || is_playlist) && A.hist_len > 0) ? "Назад" : "Главная";
		const HintPair hints[] = {
			{ "←", "Меню" },
			{ "A", "Играть" },
			{ "Y", "Лайк / 1с скрыть" },
			{ "RT", "Исполнитель" },
			{ "X", x_lbl },
			{ "B", b_lbl },
		};
		draw_hint_row(panel_x, panel_w, panel_bottom - 18.0f, hints, 6);
	}

	anim_panel_pop();
	ui_rect_stroke(panel_x, panel_y, panel_w, panel_h, 16.0f, 1.0f, panel_border_col());
	draw_winter_panel_trim(panel_x, panel_y, panel_w, 16.0f, 1, 1, 202u);
	draw_toast(panel_x, panel_y, panel_w);
	draw_player_bar(w, h);
}

// Compact single-screen artist showcase (Layout C): header + horizontal releases row + popular tracks.
static void draw_artist(uint32_t w, uint32_t h)
{
	const float fw = (float)w;
	const float fh = (float)h;
	const float panel_x = (float)SIDEBAR_W;
	const float panel_y = (float)SHELL_PAD;
	const float panel_w = fw - panel_x - (float)SHELL_PAD;
	const float panel_bottom = ui_panel_bottom(h);
	const float panel_h = panel_bottom - panel_y;

	const YmArtist *const ar = &A.artist.artist;
	uint32_t acc_top = 0, acc_bot = 0;
	const XsdkTexture *const av_tex = ar->cover_uri[0] ? cover_find_hd(ar->cover_uri, &acc_top, &acc_bot) : NULL;

	draw_shell_bg(fw, fh);
	draw_sidebar(panel_bottom);

	ui_grad_v(panel_x, panel_y, panel_w, panel_h, 16.0f, panel_bg_top(), panel_bg_bot());
	if (A.cfg.winter)
		draw_winter_snow_layer(panel_x + 2.0f, panel_y + 2.0f, panel_w - 4.0f, panel_h - 4.0f,
			winter_flake_count(1), 0.34f, 0.80f, 0.68f, 250u, 0);

	const uint32_t wash_target = adaptive_wash_top(acc_top, av_tex != NULL, 0x3C6366F1u);
	if (!AN.artist_wash_init) {
		AN.artist_wash_init = 1;
		AN.artist_wash = wash_target;
	} else {
		AN.artist_wash = anim_damp_argb(AN.artist_wash, wash_target, 7.5f);
	}
	ui_grad_v(panel_x, panel_y, panel_w, 180.0f, 16.0f, AN.artist_wash, A.cfg.winter ? 0x000A111Fu : 0x00141414u);
	anim_panel_push(panel_x, panel_y, panel_w, panel_h);

	const float inner_x = panel_x + 28.0f;
	const float inner_w = panel_w - 56.0f;

	// Compact header: 86px circular avatar + name + stats + refresh pill.
	const float av_s = 86.0f;
	const float av_x = inner_x;
	const float av_y = panel_y + 20.0f;
	draw_avatar_art(av_x, av_y, av_s, av_tex, 1.5f, 0x30FFFFFFu);

	const float ref_w = 134.0f;
	const float ref_x = inner_x + inner_w - ref_w;
	const float ref_y = av_y + 27.0f;
	ui_quad(ref_x, ref_y, ref_w, 32.0f, 16.0f, 0.0f, UIM_GLASS);
	ui_rect_stroke(ref_x, ref_y, ref_w, 32.0f, 16.0f, 1.0f, 0x24FFFFFFu);
	draw_inline_cap(ref_x + 8.0f, ref_y + 16.0f, "X", 0);
	ui_icon(UI_ICON_REFRESH, ref_x + 35.0f, ref_y + 9.0f, 14.0f, UIM_TEXT);
	ui_font_draw(UI_FONT_SM_B, ref_x + 54.0f, text_cy(UI_FONT_SM_B, ref_y, 32.0f) - 0.5f, UIM_TEXT, "Обновить");

	const char *const fav_id = (ar->id[0] ? ar->id : A.artist_want_id);
	const int ar_liked = liked_artists_has(fav_id);
	const int fav_focused = !A.nav_focus && A.artist_focus == -1;
	const char *const fav_lbl = ar_liked ? "В избранном" : "В избранное";
	const char *const fav_key = A.artist_focus == 1 ? "LS" : "Y";
	float fav_lw = 0.0f;
	float fav_kw = 0.0f;
	ui_font_measure(UI_FONT_SM_B, fav_lbl, &fav_lw, NULL);
	ui_font_measure(UI_FONT_XS, fav_key, &fav_kw, NULL);
	const float fav_cap_w = fav_kw + 10.0f < 20.0f ? 20.0f : fav_kw + 10.0f;
	const float fav_w = 8.0f + fav_cap_w + 7.0f + 14.0f + 6.0f + fav_lw + 14.0f;
	const float fav_x = ref_x - 10.0f - fav_w;
	const uint32_t fav_bg = ar_liked ? (fav_focused ? 0x48FF4D5Au : 0x2EFF4D5Au)
		: (fav_focused ? UIM_GLASS_HI : UIM_GLASS);
	const uint32_t fav_br = fav_focused ? UIM_FOCUS : (ar_liked ? 0x7AFF4D5Au : 0x24FFFFFFu);
	ui_quad(fav_x, ref_y, fav_w, 32.0f, 16.0f, 0.0f, fav_bg);
	ui_rect_stroke(fav_x, ref_y, fav_w, 32.0f, 16.0f, fav_focused ? 1.8f : 1.0f, fav_br);
	draw_inline_cap(fav_x + 8.0f, ref_y + 16.0f, fav_key, 0);
	const float heart_x = fav_x + 8.0f + fav_cap_w + 7.0f;
	ui_icon(ar_liked ? UI_ICON_HEART_FILL : UI_ICON_HEART, heart_x, ref_y + 9.0f, 14.0f,
		ar_liked ? UIM_HEART : UIM_TEXT);
	ui_font_draw(UI_FONT_SM_B, heart_x + 20.0f, text_cy(UI_FONT_SM_B, ref_y, 32.0f) - 0.5f,
		ar_liked ? 0xFFFFD6DAu : UIM_TEXT, fav_lbl);

	const float tx = av_x + av_s + 20.0f;
	const float tmax = fav_x - tx - 16.0f;
	const char *aname = ar->name[0] ? ar->name : (A.artist_want_name[0] ? A.artist_want_name : "Исполнитель");
	ui_font_draw(UI_FONT_XS, tx, av_y + 3.0f, 0xB8FFFFFFu, "ИСПОЛНИТЕЛЬ");
	ui_font_draw_ellipsis(UI_FONT_XL, tx, av_y + 18.0f, tmax, UIM_TEXT, aname);

	char meta[256];
	draw_artist_meta_line(ar, meta, sizeof meta);
	if (!meta[0] && A.artist.tracks.count > 0)
		snprintf(meta, sizeof meta, "%d %s", A.artist.tracks.count, ru_tracks_word(A.artist.tracks.count));
	if (meta[0])
		ui_font_draw_ellipsis(UI_FONT_SM, tx, av_y + 64.0f, tmax, UIM_TEXT_SUB, meta);

	const float list_bottom = panel_bottom - 36.0f;
	const JobKind ak = worker_active_kind();
	const int loading = (ak == JOB_ARTIST || A.pending_act == PEND_ARTIST) && !A.artist_loaded;
	const int has_content = A.artist.album_count > 0 || A.artist.tracks.count > 0;

	if (loading || !has_content) {
		const float mid = panel_x + panel_w * 0.5f;
		const float cy = (av_y + av_s + list_bottom) * 0.5f - 20.0f;
		ui_quad(mid - 32.0f, cy - 32.0f, 64.0f, 64.0f, 32.0f, 0.0f, 0xFF1E1E23u);
		ui_rect_stroke(mid - 32.0f, cy - 32.0f, 64.0f, 64.0f, 32.0f, 1.0f, UIM_BORDER);
		ui_icon(UI_ICON_NOTE, mid - 14.0f, cy - 14.0f, 28.0f, loading ? UIM_AMBER : UIM_TEXT_DIM);
		if (loading) {
			char line[64];
			snprintf(line, sizeof line, "Загружаем страницу%s", animated_dots());
			text_centered_in(UI_FONT_LG, panel_x, panel_w, cy + 48.0f, UIM_TEXT, line);
		} else {
			text_centered_in(UI_FONT_LG, panel_x, panel_w, cy + 48.0f, UIM_TEXT, "Нет данных об исполнителе");
			text_centered_in(UI_FONT_SM, panel_x, panel_w, cy + 80.0f, UIM_TEXT_SUB,
				"Нажмите X, чтобы повторить загрузку, или B для возврата");
		}
	} else {
		float cur_y = panel_y + 118.0f;

		// Horizontal smoothly-scrollable row of 4 compact release/album tiles.
		if (A.artist.album_count > 0) {
			const int ac = A.artist.album_count;
			const int vis = 4;
			const float gap = 12.0f;
			const float card_w = (inner_w - gap * (float)(vis - 1)) / (float)vis;
			const float card_h = 76.0f;
			const float pitch = card_w + gap;
			const int max_first = ac > vis ? ac - vis : 0;
			const int alb_focused = !A.nav_focus && A.artist_focus == 0;
			const uint32_t atag = anim_str_hash(A.artist_want_id);
			if (!AN.alb_init || AN.alb_tag != atag) {
				AN.alb_init = 1;
				AN.alb_tag = atag;
				AN.alb_first = A.artist_alb_sel >= vis ? A.artist_alb_sel - vis + 1 : 0;
				if (AN.alb_first > max_first)
					AN.alb_first = max_first;
				AN.alb_scroll_x = (float)AN.alb_first * pitch;
				AN.alb_scroll_v = 0.0f;
				AN.alb_sel_pos = (float)A.artist_alb_sel * pitch;
				AN.alb_sel_v = 0.0f;
				AN.alb_sel_a = alb_focused ? 1.0f : 0.0f;
			} else {
				if (A.artist_alb_sel < AN.alb_first)
					AN.alb_first = A.artist_alb_sel;
				else if (A.artist_alb_sel >= AN.alb_first + vis)
					AN.alb_first = A.artist_alb_sel - vis + 1;
				if (AN.alb_first > max_first)
					AN.alb_first = max_first;
				if (AN.alb_first < 0)
					AN.alb_first = 0;
				anim_spring(&AN.alb_scroll_x, &AN.alb_scroll_v, (float)AN.alb_first * pitch, 0.080f, 0.15f);
				anim_spring(&AN.alb_sel_pos, &AN.alb_sel_v, (float)A.artist_alb_sel * pitch, 0.060f, 0.15f);
				AN.alb_sel_a = anim_damp(AN.alb_sel_a, alb_focused ? 1.0f : 0.0f, 16.0f, 0.005f);
			}
			const int first = AN.alb_first;

			ui_font_draw(UI_FONT_XS, inner_x + 2.0f, cur_y, alb_focused ? UIM_AMBER : UIM_TEXT_DIM,
				"РЕЛИЗЫ И АЛЬБОМЫ");
			char rinfo[64];
			if (ac > vis)
				snprintf(rinfo, sizeof rinfo, "%s %d/%d %s", first > 0 ? "<" : "", A.artist_alb_sel + 1, ac,
					first + vis < ac ? ">" : "");
			else
				snprintf(rinfo, sizeof rinfo, "%d", ac);
			text_right_at(UI_FONT_XS, inner_x + inner_w - 2.0f, cur_y,
				alb_focused ? UIM_TEXT_SUB : UIM_TEXT_DIM, rinfo);

			const float cy = cur_y + 19.0f;
			ui_clip_push((int32_t)inner_x - 2, (int32_t)cy - 2, (int32_t)inner_w + 4, (int32_t)card_h + 4);
			int i0 = (int)(AN.alb_scroll_x / pitch) - 1;
			int i1 = i0 + vis + 2;
			if (i0 < 0)
				i0 = 0;
			if (i1 >= ac)
				i1 = ac - 1;
			for (int idx = i0; idx <= i1; idx++) {
				const float cx = inner_x + (float)idx * pitch - AN.alb_scroll_x;
				ui_quad(cx, cy, card_w, card_h, 12.0f, 0.0f, A.cfg.winter ? 0xFF111E33u : 0xFF1A1A1Fu);
				ui_rect_stroke(cx, cy, card_w, card_h, 12.0f, 1.0f,
					A.cfg.winter ? 0x26BAE6FDu : 0x1AFFFFFFu);
			}
			if (AN.alb_sel_a > 0.01f) {
				const float sx = inner_x + AN.alb_sel_pos - AN.alb_scroll_x;
				ui_quad(sx, cy, card_w, card_h, 12.0f, 0.0f,
					ui_with_alpha(A.cfg.winter ? 0x001D3252u : 0x00282830u, (uint32_t)(0xE0 * AN.alb_sel_a)));
			}
			for (int idx = i0; idx <= i1; idx++) {
				const YmAlbum *const al = &A.artist.albums[idx];
				const float cx = inner_x + (float)idx * pitch - AN.alb_scroll_x;
				const int sel = alb_focused && idx == A.artist_alb_sel;

				const float cs = 58.0f;
				const float cov_x = cx + 9.0f;
				const float cov_y = cy + (card_h - cs) * 0.5f;
				const XsdkTexture *const ctex = al->cover_uri[0] ? cover_find(al->cover_uri) : NULL;
				draw_cover_art(cov_x, cov_y, cs, 8.0f, ctex, ctex ? 0x1EFFFFFFu : 0u);

				const float atx = cov_x + cs + 10.0f;
				const float amax = cx + card_w - atx - 10.0f;
				ui_font_draw_ellipsis(UI_FONT_SM_B, atx, cy + 16.0f, amax, sel ? UIM_AMBER : UIM_TEXT, al->title);
				char asub[64];
				if (al->year > 0)
					snprintf(asub, sizeof asub, "%d · %s", al->year, album_type_label(al->type, 0));
				else
					snprintf(asub, sizeof asub, "%s", album_type_label(al->type, 0));
				ui_font_draw_ellipsis(UI_FONT_XS, atx, cy + 40.0f, amax, sel ? 0xFFC8C8D0u : UIM_TEXT_SUB, asub);
			}
			if (AN.alb_sel_a > 0.01f) {
				const float sx = inner_x + AN.alb_sel_pos - AN.alb_scroll_x;
				ui_rect_stroke(sx, cy, card_w, card_h, 12.0f, 1.9f,
					ui_with_alpha(UIM_AMBER, (uint32_t)(255.0f * AN.alb_sel_a)));
			}
			ui_clip_pop();
			cur_y = cy + card_h + 14.0f;
		}

		// Popular & catalog tracks below.
		if (A.artist.tracks.count > 0) {
			const int trk_focused = !A.nav_focus && A.artist_focus == 1;
			ui_font_draw(UI_FONT_XS, inner_x + 2.0f, cur_y, trk_focused ? UIM_AMBER : UIM_TEXT_DIM,
				"ПОПУЛЯРНЫЕ ТРЕКИ");
			char tinfo[48];
			snprintf(tinfo, sizeof tinfo, "%d %s", A.artist.tracks.count, ru_tracks_word(A.artist.tracks.count));
			text_right_at(UI_FONT_XS, inner_x + inner_w - 2.0f, cur_y, UIM_TEXT_DIM, tinfo);
			draw_track_table(&A.artist.tracks, A.artist_trk_sel, trk_focused, inner_x, inner_w,
				cur_y + 18.0f, list_bottom, 0, &AN.track_list, 0x30000000u ^ anim_str_hash(A.artist_want_id));
		}
	}

	const char *b_lbl = A.hist_len > 0 ? "Назад" : "Главная";
	if (A.artist_focus == -1) {
		const HintPair hints[] = {
			{ "←", "Меню" },
			{ "A / Y", ar_liked ? "Убрать" : "В избранное" },
			{ "↓", "Ниже" },
			{ "X", "Обновить" },
			{ "B", b_lbl },
		};
		draw_hint_row(panel_x, panel_w, panel_bottom - 18.0f, hints, 5);
	} else if (A.artist_focus == 0 && A.artist.album_count > 0) {
		const HintPair hints[] = {
			{ "←→", "Релиз / меню" },
			{ "A", "Альбом" },
			{ "Y", ar_liked ? "Убрать" : "В избранное" },
			{ "X", "Обновить" },
			{ "B", b_lbl },
		};
		draw_hint_row(panel_x, panel_w, panel_bottom - 18.0f, hints, 5);
	} else {
		const HintPair hints[] = {
			{ "←", "Меню" },
			{ "A", "Играть" },
			{ "Y", "Трек / 1с скрыть" },
			{ "LS", ar_liked ? "Убрать артиста" : "Артист" },
			{ "RT", "Feat" },
			{ "B", b_lbl },
		};
		draw_hint_row(panel_x, panel_w, panel_bottom - 18.0f, hints, 6);
	}

	anim_panel_pop();
	ui_rect_stroke(panel_x, panel_y, panel_w, panel_h, 16.0f, 1.0f, panel_border_col());
	draw_winter_panel_trim(panel_x, panel_y, panel_w, 16.0f, 1, 1, 202u);
	draw_toast(panel_x, panel_y, panel_w);
	draw_player_bar(w, h);
}

// Playlists hub (SCR_PLAYLISTS): 3 spring-animated tabs ("Для вас" | "Подборки" | "Мои") + smooth 2-column card grid.
static void draw_playlists(uint32_t w, uint32_t h)
{
	const float fw = (float)w;
	const float fh = (float)h;
	const float panel_x = (float)SIDEBAR_W + (float)SHELL_PAD * 2.0f;
	const float panel_y = (float)SHELL_PAD;
	const float panel_w = fw - panel_x - (float)SHELL_PAD;
	const float panel_bottom = ui_panel_bottom(h);
	const float panel_h = panel_bottom - panel_y;

	draw_shell_bg(fw, fh);
	draw_sidebar(panel_bottom);

	ui_grad_v(panel_x, panel_y, panel_w, panel_h, 16.0f, panel_bg_top(), panel_bg_bot());
	if (A.cfg.winter)
		draw_winter_snow_layer(panel_x + 2.0f, panel_y + 2.0f, panel_w - 4.0f, panel_h - 4.0f,
			winter_flake_count(1), 0.34f, 0.80f, 0.68f, 250u, 0);

	static const uint32_t tab_wash[YM_PL_COUNT] = { 0x448B5CF6u, 0x426366F1u, 0x44EC4899u, 0x480EA5E9u };
	const int tab = (A.pl_tab >= 0 && A.pl_tab < YM_PL_COUNT) ? A.pl_tab : 0;
	if (!AN.list_wash_init) {
		AN.list_wash_init = 1;
		AN.list_wash = tab_wash[tab];
	} else {
		AN.list_wash = anim_damp_argb(AN.list_wash, tab_wash[tab], 7.5f);
	}
	ui_grad_v(panel_x, panel_y, panel_w, 168.0f, 16.0f, AN.list_wash, A.cfg.winter ? 0x000A111Fu : 0x00141414u);
	anim_panel_push(panel_x, panel_y, panel_w, panel_h);

	const float inner_x = panel_x + 28.0f;
	const float inner_w = panel_w - 56.0f;
	const YmPlaylistList *const plist = &A.pl_cache[tab];

	ui_font_draw(UI_FONT_XS, inner_x, panel_y + 22.0f, tab == YM_PL_NEWYEAR ? 0xD8BAE6FDu : 0xB8FFFFFFu,
		tab == YM_PL_NEWYEAR ? "НОВЫЙ ГОД · ЯНДЕКС МУЗЫКА" : "КОЛЛЕКЦИЯ · ЯНДЕКС МУЗЫКА");
	ui_font_draw(UI_FONT_XL, inner_x, panel_y + 38.0f, UIM_TEXT, "Плейлисты");
	char sub[192];
	static const char *const tab_desc[YM_PL_COUNT] = {
		"Плейлист дня, Премьера, Дежавю, Тайник",
		"Новые и редакционные подборки Яндекса",
		"Ваши плейлисты и сохранённые подборки",
		"Новогодние и зимние подборки Яндекс Музыки",
	};
	if (plist->count > 0)
		snprintf(sub, sizeof sub, "%s · %d %s", tab_desc[tab], plist->count, ru_playlists_word(plist->count));
	else
		snprintf(sub, sizeof sub, "%s", tab_desc[tab]);

	// 4-way segmented tab control on the right: [LS] | Для вас | Подборки | Мои | ❄ Новый год
	const float seg_w = 480.0f;
	const float seg_h = 42.0f;
	const float seg_x = inner_x + inner_w - seg_w;
	const float seg_y = panel_y + 38.0f;
	ui_font_draw_ellipsis(UI_FONT_SM, inner_x, panel_y + 82.0f, inner_w - seg_w - 18.0f, UIM_TEXT_SUB, sub);
	ui_quad(seg_x, seg_y, seg_w, seg_h, seg_h * 0.5f, 0.0f, A.cfg.winter ? 0xFF101D30u : 0xFF1B1B20u);
	const int ptab_hi = A.pl_tab_focus && !A.nav_focus;
	ui_rect_stroke(seg_x, seg_y, seg_w, seg_h, seg_h * 0.5f, ptab_hi ? 1.8f : 1.0f,
		ptab_hi ? (tab == YM_PL_NEWYEAR ? 0xFF7DD3FCu : UIM_AMBER) : (A.cfg.winter ? 0x30BAE6FDu : 0x22FFFFFFu));
	const float cap_w = draw_inline_cap(seg_x + 8.0f, seg_y + seg_h * 0.5f, "LS", 0);
	const float tabs_x = seg_x + 12.0f + cap_w;
	const float tabs_w = seg_w - (tabs_x - seg_x) - 4.0f;
	const float tws[YM_PL_COUNT] = {
		tabs_w * 0.23f,
		tabs_w * 0.27f,
		tabs_w * 0.17f,
		tabs_w - tabs_w * 0.67f,
	};
	const float txs[YM_PL_COUNT] = {
		tabs_x,
		tabs_x + tws[0],
		tabs_x + tws[0] + tws[1],
		tabs_x + tws[0] + tws[1] + tws[2],
	};
	const float th = seg_h - 8.0f;
	const float ty = seg_y + 4.0f;
	if (!AN.ptab_pill_init) {
		AN.ptab_pill_init = 1;
		AN.ptab_pill_x = txs[tab];
		AN.ptab_pill_xv = 0.0f;
		AN.ptab_pill_w = tws[tab];
		AN.ptab_pill_wv = 0.0f;
		for (int i = 0; i < YM_PL_COUNT; i++)
			AN.ptab_blend[i] = i == tab ? 1.0f : 0.0f;
	} else {
		anim_spring(&AN.ptab_pill_x, &AN.ptab_pill_xv, txs[tab], 0.062f, 0.15f);
		anim_spring(&AN.ptab_pill_w, &AN.ptab_pill_wv, tws[tab], 0.062f, 0.15f);
		for (int i = 0; i < YM_PL_COUNT; i++)
			AN.ptab_blend[i] = anim_damp(AN.ptab_blend[i], i == tab ? 1.0f : 0.0f, 16.0f, 0.005f);
	}
	const uint32_t pill_col = ui_lerp_argb(UIM_AMBER, 0xFF7DD3FCu, AN.ptab_blend[YM_PL_NEWYEAR]);
	ui_quad(AN.ptab_pill_x, ty, AN.ptab_pill_w, th, th * 0.5f, 0.0f, pill_col);
	static const char *const tab_lbl[YM_PL_COUNT] = { "Для вас", "Подборки", "Мои", "Новый год" };
	for (int i = 0; i < YM_PL_COUNT; i++) {
		const float lcy = text_cy(UI_FONT_SM_B, ty, th) - 0.5f;
		if (i == YM_PL_NEWYEAR) {
			float lw = 0.0f;
			ui_font_measure(UI_FONT_SM_B, tab_lbl[i], &lw, NULL);
			const float sr = 4.2f;
			const float gap = 5.0f;
			const float tot = sr * 2.0f + gap + lw;
			const float lx = txs[i] + (tws[i] - tot) * 0.5f;
			draw_snowflake_mark(lx + sr, ty + th * 0.5f, sr,
				ui_lerp_argb(0xFF7DD3FCu, UIM_TEXT_DARK, AN.ptab_blend[i]));
			ui_font_draw(UI_FONT_SM_B, lx + sr * 2.0f + gap, lcy,
				ui_lerp_argb(0xFFD0ECFFu, UIM_TEXT_DARK, AN.ptab_blend[i]), tab_lbl[i]);
		} else {
			text_centered_in(UI_FONT_SM_B, txs[i], tws[i], lcy,
				ui_lerp_argb(UIM_TEXT_SUB, UIM_TEXT_DARK, AN.ptab_blend[i]), tab_lbl[i]);
		}
	}

	const float grid_top = panel_y + 114.0f;
	const float grid_bottom = panel_bottom - 38.0f;
	const float tab_e = AN.ptab_t < 0.999f ? anim_ease_out(AN.ptab_t) : 1.0f;
	ui_xform_push((1.0f - tab_e) * 14.0f * AN.ptab_dir, 0.0f, 0.25f + 0.75f * tab_e);

	if (plist->count > 0) {
		const int cols = 2;
		const float gap_x = 14.0f;
		const float gap_y = 12.0f;
		const float card_w = (inner_w - gap_x) / (float)cols;
		const float avail_h = grid_bottom - grid_top;
		const float card_h = 84.0f;
		const float pitch_x = card_w + gap_x;
		const float pitch_y = card_h + gap_y;
		int vis_rows = (int)((avail_h + gap_y) / pitch_y);
		if (vis_rows < 1)
			vis_rows = 1;
		const int total_rows = (plist->count + cols - 1) / cols;
		const int max_first = total_rows > vis_rows ? total_rows - vis_rows : 0;
		int sel = A.pl_sel[tab];
		if (sel < 0)
			sel = 0;
		if (sel >= plist->count)
			sel = plist->count - 1;
		const int sel_row = sel / cols;
		const int sel_col = sel % cols;
		const int focused = !A.nav_focus && !A.pl_tab_focus;

		if (!AN.pl_grid_init || AN.pl_grid_tab != tab) {
			AN.pl_grid_init = 1;
			AN.pl_grid_tab = tab;
			AN.pl_grid_first_row = sel_row >= vis_rows ? sel_row - vis_rows + 1 : 0;
			if (AN.pl_grid_first_row > max_first)
				AN.pl_grid_first_row = max_first;
			AN.pl_scroll_y = (float)AN.pl_grid_first_row * pitch_y;
			AN.pl_scroll_v = 0.0f;
			AN.pl_sel_x = (float)sel_col * pitch_x;
			AN.pl_sel_xv = 0.0f;
			AN.pl_sel_y = (float)sel_row * pitch_y;
			AN.pl_sel_yv = 0.0f;
			AN.pl_sel_a = focused ? 1.0f : 0.0f;
		} else {
			if (sel_row < AN.pl_grid_first_row)
				AN.pl_grid_first_row = sel_row;
			else if (sel_row >= AN.pl_grid_first_row + vis_rows)
				AN.pl_grid_first_row = sel_row - vis_rows + 1;
			if (AN.pl_grid_first_row > max_first)
				AN.pl_grid_first_row = max_first;
			if (AN.pl_grid_first_row < 0)
				AN.pl_grid_first_row = 0;
			anim_spring(&AN.pl_scroll_y, &AN.pl_scroll_v, (float)AN.pl_grid_first_row * pitch_y, 0.075f, 0.15f);
			anim_spring(&AN.pl_sel_x, &AN.pl_sel_xv, (float)sel_col * pitch_x, 0.058f, 0.15f);
			anim_spring(&AN.pl_sel_y, &AN.pl_sel_yv, (float)sel_row * pitch_y, 0.058f, 0.15f);
			AN.pl_sel_a = anim_damp(AN.pl_sel_a, focused ? 1.0f : 0.0f, 16.0f, 0.005f);
		}

		ui_clip_push((int32_t)inner_x - 3, (int32_t)grid_top - 3, (int32_t)inner_w + 6, (int32_t)avail_h + 6);
		int r0 = (int)(AN.pl_scroll_y / pitch_y) - 1;
		int r1 = r0 + vis_rows + 2;
		if (r0 < 0)
			r0 = 0;
		if (r1 >= total_rows)
			r1 = total_rows - 1;
		for (int r = r0; r <= r1; r++) {
			for (int c = 0; c < cols; c++) {
				const int idx = r * cols + c;
				if (idx >= plist->count)
					break;
				const float cx = inner_x + (float)c * pitch_x;
				const float cy = grid_top + (float)r * pitch_y - AN.pl_scroll_y;
				ui_quad(cx, cy, card_w, card_h, 14.0f, 0.0f, A.cfg.winter ? 0xFF111E33u : 0xFF1A1A20u);
				ui_rect_stroke(cx, cy, card_w, card_h, 14.0f, 1.0f, A.cfg.winter ? 0x26BAE6FDu : 0x1AFFFFFFu);
			}
		}
		if (AN.pl_sel_a > 0.01f) {
			const float sx = inner_x + AN.pl_sel_x;
			const float sy = grid_top + AN.pl_sel_y - AN.pl_scroll_y;
			ui_quad(sx, sy, card_w, card_h, 14.0f, 0.0f,
				ui_with_alpha(A.cfg.winter ? 0x001D3252u : 0x00282832u, (uint32_t)(0xE6 * AN.pl_sel_a)));
		}
		for (int r = r0; r <= r1; r++) {
			for (int c = 0; c < cols; c++) {
				const int idx = r * cols + c;
				if (idx >= plist->count)
					break;
				const YmPlaylist *const pl = &plist->items[idx];
				const float cx = inner_x + (float)c * pitch_x;
				const float cy = grid_top + (float)r * pitch_y - AN.pl_scroll_y;
				const int is_sel = focused && idx == sel;
				const float cs = 64.0f;
				const float cov_x = cx + 10.0f;
				const float cov_y = cy + (card_h - cs) * 0.5f;
				const XsdkTexture *const ctex = pl->cover_uri[0] ? cover_find(pl->cover_uri) : NULL;
				if (ctex) {
					draw_cover_art(cov_x, cov_y, cs, 10.0f, ctex, 0x20FFFFFFu);
				} else {
					if (tab == YM_PL_NEWYEAR) {
						ui_grad_4(cov_x, cov_y, cs, cs, 10.0f, 0xFF0EA5E9u, 0xFF38BDF8u, 0xFF1D4ED8u, 0xFF0369A1u);
						draw_snowflake_mark(cov_x + cs * 0.5f, cov_y + cs * 0.5f, cs * 0.22f, 0xFFFFFFFFu);
					} else {
						if (tab == YM_PL_PERSONAL)
							ui_grad_4(cov_x, cov_y, cs, cs, 10.0f, 0xFF8B5CF6u, 0xFFEC4899u, 0xFFF59E0Bu, 0xFF6366F1u);
						else if (tab == YM_PL_EDITORIAL)
							ui_grad_4(cov_x, cov_y, cs, cs, 10.0f, 0xFF3B82F6u, 0xFF6366F1u, 0xFF06B6D4u, 0xFF4F46E5u);
						else
							ui_grad_4(cov_x, cov_y, cs, cs, 10.0f, 0xFFEC4899u, 0xFFF43F5Eu, 0xFF9333EAu, 0xFFFB7185u);
						ui_icon(tab == YM_PL_PERSONAL ? UI_ICON_SPARK : UI_ICON_MUSIC_NAV, cov_x + 20.0f, cov_y + 20.0f,
							24.0f, 0xFFFFFFFFu);
					}
					ui_rect_stroke(cov_x, cov_y, cs, cs, 10.0f, 1.0f, 0x24FFFFFFu);
				}

				const float tx = cov_x + cs + 14.0f;
				const float right_pad = pl->is_liked ? 38.0f : 14.0f;
				const float tmax = cx + card_w - tx - right_pad;
				ui_font_draw_ellipsis(UI_FONT_MD, tx, cy + 16.0f, tmax, is_sel ? UIM_AMBER : UIM_TEXT, pl->title);
				const char *line2 = pl->subtitle[0] ? pl->subtitle
					: (pl->owner_name[0]
							? pl->owner_name
							: (pl->is_mine ? "Мой плейлист"
										   : (tab == YM_PL_NEWYEAR
													   ? "Новогодняя подборка"
													   : (tab == YM_PL_PERSONAL ? "Собрано для вас"
																				: "Подборка Яндекса"))));
				ui_font_draw_ellipsis(UI_FONT_SM, tx, cy + 40.0f, tmax, is_sel ? 0xFFD4D4DCu : UIM_TEXT_SUB, line2);
				char meta[96];
				if (pl->track_count > 0 && pl->is_mine)
					snprintf(meta, sizeof meta, "%d %s · Мой", pl->track_count, ru_tracks_word(pl->track_count));
				else if (pl->track_count > 0 && pl->is_liked)
					snprintf(meta, sizeof meta, "%d %s · В избранном", pl->track_count,
						ru_tracks_word(pl->track_count));
				else if (pl->track_count > 0)
					snprintf(meta, sizeof meta, "%d %s", pl->track_count, ru_tracks_word(pl->track_count));
				else
					snprintf(meta, sizeof meta, "%s", pl->is_mine ? "Мой" : (pl->is_liked ? "В избранном" : "Плейлист"));
				ui_font_draw_ellipsis(UI_FONT_XS, tx, cy + 61.0f, tmax, UIM_TEXT_DIM, meta);
				if (pl->is_liked)
					ui_icon(UI_ICON_HEART_FILL, cx + card_w - 30.0f, cy + (card_h - 16.0f) * 0.5f, 16.0f, UIM_HEART);
			}
		}
		if (AN.pl_sel_a > 0.01f) {
			const float sx = inner_x + AN.pl_sel_x;
			const float sy = grid_top + AN.pl_sel_y - AN.pl_scroll_y;
			ui_rect_stroke(sx, sy, card_w, card_h, 14.0f, 1.8f,
				ui_with_alpha(UIM_FOCUS, (uint32_t)(0xF0 * AN.pl_sel_a)));
		}
		ui_clip_pop();

		// Subtle vertical scrollbar when more than one page of rows.
		if (total_rows > vis_rows) {
			const float sb_x = inner_x + inner_w + 10.0f;
			const float sb_h = avail_h - 8.0f;
			const float thumb_h = fmaxf(28.0f, sb_h * ((float)vis_rows / (float)total_rows));
			const float frac = max_first > 0 ? fminf(1.0f, fmaxf(0.0f, AN.pl_scroll_y / ((float)max_first * pitch_y)))
											 : 0.0f;
			ui_quad(sb_x, grid_top + 4.0f, 3.0f, sb_h, 1.5f, 0.0f, 0x22FFFFFFu);
			ui_quad(sb_x, grid_top + 4.0f + (sb_h - thumb_h) * frac, 3.0f, thumb_h, 1.5f, 0.0f, 0x78FFFFFFu);
		}
	} else {
		const float mid = panel_x + panel_w * 0.5f;
		const float cy = (grid_top + grid_bottom) * 0.5f - 24.0f;
		const JobKind ak = worker_active_kind();
		const int loading = ak == JOB_PLAYLISTS || A.pending_act == PEND_PLAYLISTS;
		ui_quad(mid - 32.0f, cy - 32.0f, 64.0f, 64.0f, 32.0f, 0.0f, 0xFF1E1E23u);
		ui_rect_stroke(mid - 32.0f, cy - 32.0f, 64.0f, 64.0f, 32.0f, 1.0f, UIM_BORDER);
		if (tab == YM_PL_NEWYEAR)
			draw_snowflake_mark(mid, cy, 13.0f, loading ? 0xFF7DD3FCu : UIM_TEXT_DIM);
		else
			ui_icon(tab == YM_PL_PERSONAL ? UI_ICON_SPARK : UI_ICON_MUSIC_NAV, mid - 14.0f, cy - 14.0f, 28.0f,
				loading ? UIM_AMBER : UIM_TEXT_DIM);
		if (loading) {
			char line[64];
			snprintf(line, sizeof line, "Загружаем плейлисты%s", animated_dots());
			text_centered_in(UI_FONT_LG, panel_x, panel_w, cy + 48.0f, UIM_TEXT, line);
		} else {
			text_centered_in(UI_FONT_LG, panel_x, panel_w, cy + 48.0f, UIM_TEXT, "Плейлистов пока нет");
			text_centered_in(UI_FONT_SM, panel_x, panel_w, cy + 80.0f, UIM_TEXT_SUB,
				"Нажмите X, чтобы обновить раздел, или LS для другой вкладки");
		}
	}

	ui_xform_pop();
	const int sel_liked = (plist->count > 0 && A.pl_sel[tab] < plist->count && plist->items[A.pl_sel[tab]].is_liked);
	const HintPair hints[] = {
		{ "←", "Меню" },
		{ "A", "Открыть" },
		{ "Y", sel_liked ? "Убрать" : "Лайк" },
		{ "LS", "Вкладки" },
		{ "X", "Обновить" },
		{ "B", "Главная" },
	};
	draw_hint_row(panel_x, panel_w, panel_bottom - 18.0f, hints, 6);

	anim_panel_pop();
	ui_rect_stroke(panel_x, panel_y, panel_w, panel_h, 16.0f, 1.0f, panel_border_col());
	draw_winter_panel_trim(panel_x, panel_y, panel_w, 16.0f, 1, 1, 202u);
	draw_toast(panel_x, panel_y, panel_w);
	draw_player_bar(w, h);
}

// Compact modal popup shown when pressing RT on a track with 2+ (feat) artists.
static void draw_artist_picker(uint32_t w, uint32_t h)
{
	const float fw = (float)w;
	const float fh = (float)h;
	const float vis = anim_ease_out(AN.pick_vis);
	if (vis <= 0.005f)
		return;
	ui_quad(0.0f, 0.0f, fw, fh, 0.0f, 0.0f, ui_with_alpha(0x00060609u, (uint32_t)(0xB8 * vis)));

	ui_xform_push(0.0f, (1.0f - vis) * 20.0f, vis);
	const int count = A.artist_pick_count;
	const float row_h = 48.0f;
	const float card_w = 460.0f;
	const float card_h = 116.0f + (float)count * row_h;
	const float cx = (fw - card_w) * 0.5f;
	const float cy = (fh - card_h) * 0.5f;

	ui_grad_v(cx, cy, card_w, card_h, 16.0f, A.cfg.winter ? 0xFF101D32u : 0xFF1A1A20u,
		A.cfg.winter ? 0xFF0A1322u : 0xFF131317u);
	ui_rect_stroke(cx, cy, card_w, card_h, 16.0f, 1.2f, A.cfg.winter ? 0x44BAE6FDu : 0x2CFFFFFFu);

	ui_font_draw(UI_FONT_XS, cx + 24.0f, cy + 20.0f, UIM_TEXT_DIM, "НЕСКОЛЬКО ИСПОЛНИТЕЛЕЙ");
	ui_font_draw(UI_FONT_LG, cx + 24.0f, cy + 36.0f, UIM_TEXT, "Выберите исполнителя");

	const float ry0 = cy + 72.0f;
	const float rh = row_h - 4.0f;
	anim_spring(&AN.pick_sel_y, &AN.pick_sel_v, (float)A.artist_pick_sel * row_h, 0.060f, 0.15f);
	for (int i = 0; i < count; i++) {
		const float ry = ry0 + (float)i * row_h;
		ui_quad(cx + 18.0f, ry, card_w - 36.0f, rh, 10.0f, 0.0f,
			A.cfg.winter ? 0xFF13223Au : 0xFF1E1E24u);
	}
	const float sy = ry0 + AN.pick_sel_y;
	ui_quad(cx + 18.0f, sy, card_w - 36.0f, rh, 10.0f, 0.0f, A.cfg.winter ? 0xFF1E3456u : UIM_CARD_HI);
	ui_rect_stroke(cx + 18.0f, sy, card_w - 36.0f, rh, 10.0f, 1.4f, UIM_AMBER);
	ui_quad(cx + 22.0f, sy + 11.0f, 3.0f, rh - 22.0f, 1.5f, 0.0f, UIM_AMBER);

	for (int i = 0; i < count; i++) {
		const float ry = ry0 + (float)i * row_h;
		const int sel = i == A.artist_pick_sel;
		ui_font_draw_ellipsis(UI_FONT_MD, cx + 36.0f, text_cy(UI_FONT_MD, ry, rh) - 0.5f, card_w - 92.0f,
			sel ? UIM_AMBER : UIM_TEXT, A.artist_pick_items[i].name);
		ui_icon(UI_ICON_CHEVRON_R, cx + card_w - 48.0f, ry + (rh - 16.0f) * 0.5f, 16.0f,
			sel ? UIM_AMBER : UIM_TEXT_DIM);
	}

	static const HintPair hints[] = {
		{ "↑↓", "Выбор" },
		{ "A", "Открыть" },
		{ "B", "Отмена" },
	};
	draw_hint_row(cx, card_w, cy + card_h - 20.0f, hints, 3);
	draw_winter_panel_trim(cx, cy, card_w, 16.0f, 0, 0, 311u);
	ui_xform_pop();
}

static void theme_pick_open(void)
{
	A.theme_pick_open = 1;
	A.theme_pick_prev_winter = A.cfg.winter ? 1 : 0;
	A.theme_pick_sel = A.theme_pick_prev_winter;
	A.theme_pick_opened_at = A.now;
	A.nav_focus = 0;
	A.lyrics_open = 0;
	A.artist_pick_open = 0;
	AN.theme_pick_pos = (float)A.theme_pick_sel;
	if (!A.cfg.animations)
		AN.theme_pick_vis = 1.0f;
}

static void theme_pick_close(int cancelled)
{
	A.theme_pick_open = 0;
	A.cfg.winter = cancelled ? A.theme_pick_prev_winter : (A.theme_pick_sel ? 1 : 0);
	A.cfg.theme_chosen = 1;
	settings_save();
	if (A.cfg.winter != A.theme_pick_prev_winter) {
		A.home_pl_sel = 0;
		A.home_pl_off = 0;
		const int pref = home_pl_order()[0];
		if (!A.pl_loaded[pref] && !A.pl_bg_requested)
			A.pl_bg_stage = 0;
	}
	A.prev_lt = 1;
	A.prev_rt = 1;
	if (!cancelled)
		set_status(A.cfg.winter ? "Выбрана зимняя тема" : "Выбрана тёмная тема");
}

static void theme_pick_handle_input(uint16_t pressed, uint16_t ls_nav)
{
	if (!A.theme_pick_open)
		return;
	if (A.now - A.theme_pick_opened_at < 0.22)
		return;
	const uint16_t nav = (uint16_t)(pressed | ls_nav);
	if (pressed & INPUT_GAMEPAD_B) {
		theme_pick_close(1);
		return;
	}
	if ((nav & INPUT_GAMEPAD_DPAD_LEFT) && A.theme_pick_sel != 0) {
		A.theme_pick_sel = 0;
		A.cfg.winter = 0;
		return;
	}
	if ((nav & INPUT_GAMEPAD_DPAD_RIGHT) && A.theme_pick_sel != 1) {
		A.theme_pick_sel = 1;
		A.cfg.winter = 1;
		return;
	}
	if (pressed & (INPUT_GAMEPAD_A | INPUT_GAMEPAD_START))
		theme_pick_close(0);
}

static const char *lyrics_size_label(int sz)
{
	static const char *const names[4] = { "Мелкий", "Обычный", "Крупный", "Огромный" };
	return names[(sz >= 0 && sz < 4) ? sz : 1];
}

static void lyrics_font_spec(int karaoke, UiFontId *out_font, float *out_scale)
{
	const int sz = (A.cfg.lyrics_size >= 0 && A.cfg.lyrics_size < 4) ? A.cfg.lyrics_size : 1;
	UiFontId f = UI_FONT_LG;
	float s = 1.0f;
	if (!karaoke) {
		switch (sz) {
		case 0: f = UI_FONT_MD; s = 1.06f; break; // ~17 px
		case 1: f = UI_FONT_LG; s = 1.00f; break; // 21 px (classic)
		case 2: f = UI_FONT_XL; s = 0.78f; break; // ~28 px (crisp 2x-oversampled downscale)
		default: f = UI_FONT_XL; s = 1.00f; break; // 36 px
		}
	} else {
		switch (sz) {
		case 0: f = UI_FONT_LG; s = 1.00f; break; // 21 px
		case 1: f = UI_FONT_XL; s = 0.78f; break; // ~28 px
		case 2: f = UI_FONT_XL; s = 1.00f; break; // 36 px
		default: f = UI_FONT_XL; s = 1.22f; break; // ~44 px
		}
	}
	if (out_font)
		*out_font = f;
	if (out_scale)
		*out_scale = s;
}

enum { SETTINGS_ROW_COUNT = 11 };

static void settings_adjust_row(int row, int dir, int activate)
{
	switch (row) {
	case 0: // Зимнее оформление
		A.cfg.winter = !A.cfg.winter;
		settings_save();
		A.home_pl_sel = 0;
		A.home_pl_off = 0;
		if (!A.pl_loaded[home_pl_order()[0]] && !A.pl_bg_requested)
			A.pl_bg_stage = 0;
		set_status(A.cfg.winter ? "Зимний режим включён" : "Зимний режим выключен");
		break;
	case 1: // Интенсивность снегопада
		A.cfg.snow_level = (A.cfg.snow_level + (dir < 0 ? 2 : 1)) % 3;
		settings_save();
		break;
	case 2: // Новогодняя гирлянда
		A.cfg.garland = !A.cfg.garland;
		settings_save();
		break;
	case 3: // Адаптивная палитра
		A.cfg.adaptive_palette = !A.cfg.adaptive_palette;
		settings_save();
		break;
	case 4: // Анимации интерфейса
		A.cfg.animations = !A.cfg.animations;
		settings_save();
		set_status(A.cfg.animations ? "Анимации включены" : "Анимации выключены");
		break;
	case 5: { // Шаг перемотки
		static const int steps[4] = { 5, 10, 15, 30 };
		int idx = 1;
		for (int i = 0; i < 4; i++)
			if (steps[i] == A.cfg.seek_step_s)
				idx = i;
		idx = (idx + (dir < 0 ? 3 : 1)) % 4;
		A.cfg.seek_step_s = steps[idx];
		settings_save();
		break;
	}
	case 6: // Перемотка на паузе
		A.cfg.seek_keep_pause = !A.cfg.seek_keep_pause;
		settings_save();
		break;
	case 7: // Индикатор скорости
		A.cfg.speed_mode = (A.cfg.speed_mode + (dir < 0 ? 2 : 1)) % 3;
		settings_save();
		break;
	case 8: // Размер текста песен
		A.cfg.lyrics_size = (A.cfg.lyrics_size + (dir < 0 ? 3 : 1)) % 4;
		settings_save();
		break;
	case 9: // Раскладка клавиатуры
		A.cfg.kb_default = (A.cfg.kb_default + (dir < 0 ? 2 : 1)) % 3;
		settings_save();
		break;
	case 10: // Очистить кэш
		if (activate)
			cache_clear_action();
		break;
	default:
		break;
	}
}

static void draw_settings(uint32_t w, uint32_t h)
{
	const float fw = (float)w;
	const float fh = (float)h;
	const float panel_x = (float)SIDEBAR_W;
	const float panel_y = (float)SHELL_PAD;
	const float panel_w = fw - panel_x - (float)SHELL_PAD;
	const float panel_bottom = ui_panel_bottom(h);
	const float panel_h = panel_bottom - panel_y;

	draw_shell_bg(fw, fh);
	draw_sidebar(panel_bottom);

	ui_grad_v(panel_x, panel_y, panel_w, panel_h, 16.0f, panel_bg_top(), panel_bg_bot());
	if (A.cfg.winter)
		draw_winter_snow_layer(panel_x + 2.0f, panel_y + 2.0f, panel_w - 4.0f, panel_h - 4.0f,
			winter_flake_count(1), 0.36f, 0.82f, 0.70f, 280u, 0);

	// Soft header wash (cool arctic glow in winter, refined slate-amber otherwise).
	ui_grad_v(panel_x, panel_y, panel_w, 150.0f, 16.0f, A.cfg.winter ? 0x3638BDF8u : 0x266366F1u,
		A.cfg.winter ? 0x000A111Fu : 0x00141414u);
	anim_panel_push(panel_x, panel_y, panel_w, panel_h);

	const float inner_x = panel_x + 30.0f;
	const float inner_w = panel_w - 60.0f;

	// Header row.
	const float hx = inner_x;
	const float hy = panel_y + 22.0f;
	ui_quad(hx, hy, 40.0f, 40.0f, 12.0f, 0.0f, A.cfg.winter ? 0x2A38BDF8u : 0x24FED42Bu);
	ui_rect_stroke(hx, hy, 40.0f, 40.0f, 12.0f, 1.0f, A.cfg.winter ? 0x557DD3FCu : 0x44FED42Bu);
	draw_settings_icon(hx + 10.0f, hy + 10.0f, 20.0f, A.cfg.winter ? 0xFF7DD3FCu : UIM_AMBER);
	ui_font_draw(UI_FONT_LG, hx + 54.0f, hy + 1.0f, UIM_TEXT, "Настройки");
	ui_font_draw(UI_FONT_SM, hx + 54.0f, hy + 26.0f, UIM_TEXT_SUB,
		"Изменения сохраняются автоматически");

	if (A.cfg.winter) {
		const char *tag = "ЗИМНИЙ РЕЖИМ";
		float tw = 0.0f;
		ui_font_measure(UI_FONT_XS, tag, &tw, NULL);
		const float pw = tw + 34.0f;
		const float px = inner_x + inner_w - pw;
		const float py = hy + 8.0f;
		ui_quad(px, py, pw, 24.0f, 12.0f, 0.0f, 0x2838BDF8u);
		ui_rect_stroke(px, py, pw, 24.0f, 12.0f, 1.0f, 0x607DD3FCu);
		draw_snowflake_mark(px + 13.0f, py + 12.0f, 4.4f, 0xFFBAE6FDu);
		ui_font_draw(UI_FONT_XS, px + 23.0f, text_cy(UI_FONT_XS, py, 24.0f) - 0.5f, 0xFFE0F2FEu, tag);
	}

	ui_quad(inner_x, panel_y + 76.0f, inner_w, 1.0f, 0.0f, 0.0f, A.cfg.winter ? 0x24BAE6FDu : UIM_DIVIDER);

	static const char *const titles[SETTINGS_ROW_COUNT] = {
		"Зимнее оформление",
		"Интенсивность снегопада",
		"Новогодняя гирлянда",
		"Адаптивная палитра",
		"Анимации интерфейса",
		"Шаг перемотки",
		"Перемотка на паузе",
		"Индикатор скорости",
		"Размер текста песен",
		"Раскладка клавиатуры",
		"Очистить кэш",
	};
	static const char *const descs[SETTINGS_ROW_COUNT] = {
		"Снег на панелях, снегопад и северное сияние",
		"Плотность и скорость снежинок в зимнем режиме",
		"Мерцающие огоньки по краю панелей в зимнем режиме",
		"Подстраивать оттенки плеера и текста под обложку трека",
		"Плавные переходы, скролл, появление обложек и фокус",
		"Интервал перемотки (RS←→ и ←→ в тексте)",
		"Продолжать ли трек после перемотки на паузе",
		"Отображение скорости загрузки внизу бокового меню",
		"Крупность шрифта в тексте и караоке (также LS в тексте)",
		"Язык при открытии встроенной клавиатуры",
		"Удалить загруженные обложки и тексты песен",
	};

	const float list_top = panel_y + 84.0f;
	const float list_bot = panel_bottom - 34.0f;
	const float row_h = 40.0f;
	const float row_gap = 4.0f;
	const float step = row_h + row_gap;
	int vis = (int)((list_bot - list_top + row_gap) / step);
	if (vis < 1)
		vis = 1;
	if (vis > SETTINGS_ROW_COUNT)
		vis = SETTINGS_ROW_COUNT;
	anim_list_step(&AN.settings_list, 0x5E770000u, SETTINGS_ROW_COUNT, A.settings_sel, !A.nav_focus, vis, step);

	static const char *const snow_names[3] = { "Лёгкий", "Средний", "Метель" };
	static const char *const spd_names[3] = { "Всегда", "При загрузке", "Скрыть" };
	static const char *const kb_names[3] = { "Авто", "RU · ЙЦУКЕН", "EN · QWERTY" };

	const float view_h = (float)vis * step - row_gap;
	ui_clip_push((int32_t)inner_x - 2, (int32_t)list_top - 2, (int32_t)inner_w + 4, (int32_t)view_h + 4);
	int i0 = (int)(AN.settings_list.scroll_y / step) - 1;
	int i1 = i0 + vis + 2;
	if (i0 < 0)
		i0 = 0;
	if (i1 >= SETTINGS_ROW_COUNT)
		i1 = SETTINGS_ROW_COUNT - 1;

	// Batch 1: all base row surfaces, sliding focus pill+border, dots, and value pills (all white_tex).
	const uint32_t base_bg = A.cfg.winter ? 0x99101D33u : 0x9919191Eu;
	const uint32_t base_br = A.cfg.winter ? 0x1ABAE6FDu : 0x0EFFFFFFu;
	for (int i = i0; i <= i1; i++) {
		const float ry = list_top + (float)i * step - AN.settings_list.scroll_y;
		ui_quad(inner_x, ry, inner_w, row_h, 11.0f, 0.0f, base_bg);
		ui_rect_stroke(inner_x, ry, inner_w, row_h, 11.0f, 1.0f, base_br);
	}
	if (AN.settings_list.sel_a > 0.01f) {
		const float sy = list_top + AN.settings_list.sel_pos - AN.settings_list.scroll_y;
		const uint32_t hi_rgb = A.cfg.winter ? 0x001A2C48u : 0x00232329u;
		ui_quad(inner_x, sy, inner_w, row_h, 11.0f, 0.0f,
			ui_with_alpha(hi_rgb, (uint32_t)(0xEB * AN.settings_list.sel_a)));
		ui_rect_stroke(inner_x, sy, inner_w, row_h, 11.0f, 1.6f,
			ui_with_alpha(UIM_FOCUS, (uint32_t)(0xE8 * AN.settings_list.sel_a)));
	}

	char vals[SETTINGS_ROW_COUNT][32];
	float pws[SETTINGS_ROW_COUNT];
	uint32_t pfgs[SETTINGS_ROW_COUNT];
	const float ph = 24.0f;

	for (int i = i0; i <= i1; i++) {
		const float ry = list_top + (float)i * step - AN.settings_list.scroll_y;
		const int sel = !A.nav_focus && (i == A.settings_sel);
		const int muted = (i == 1 || i == 2) && !A.cfg.winter;
		const int is_danger = (i == 10);

		if (i == 0)
			draw_snowflake_mark(inner_x + 22.0f, ry + row_h * 0.5f, 5.0f,
				A.cfg.winter ? 0xFF7DD3FCu : (sel ? UIM_AMBER : 0xFF7C8596u));
		else if (is_danger)
			ui_quad(inner_x + 18.0f, ry + row_h * 0.5f - 4.0f, 8.0f, 8.0f, 4.0f, 0.0f,
				sel ? UIM_TEXT_FAIL : 0x88FB7185u);
		else
			ui_quad(inner_x + 19.0f, ry + row_h * 0.5f - 3.0f, 6.0f, 6.0f, 3.0f, 0.0f,
				sel ? UIM_AMBER : (muted ? 0x38FFFFFFu : (A.cfg.winter ? 0x667DD3FCu : 0x44FFFFFFu)));

		int on_hi = 0;
		switch (i) {
		case 0:
			snprintf(vals[i], sizeof vals[i], "%s", A.cfg.winter ? "Вкл" : "Выкл");
			on_hi = A.cfg.winter;
			break;
		case 1:
			snprintf(vals[i], sizeof vals[i], "%s", snow_names[A.cfg.snow_level]);
			on_hi = A.cfg.winter;
			break;
		case 2:
			snprintf(vals[i], sizeof vals[i], "%s", A.cfg.garland ? "Вкл" : "Выкл");
			on_hi = A.cfg.winter && A.cfg.garland;
			break;
		case 3:
			snprintf(vals[i], sizeof vals[i], "%s", A.cfg.adaptive_palette ? "Вкл" : "Выкл");
			on_hi = A.cfg.adaptive_palette;
			break;
		case 4:
			snprintf(vals[i], sizeof vals[i], "%s", A.cfg.animations ? "Вкл" : "Выкл");
			on_hi = A.cfg.animations;
			break;
		case 5:
			snprintf(vals[i], sizeof vals[i], "%d с", A.cfg.seek_step_s);
			break;
		case 6:
			snprintf(vals[i], sizeof vals[i], "%s", A.cfg.seek_keep_pause ? "Держать паузу" : "Продолжать");
			on_hi = A.cfg.seek_keep_pause;
			break;
		case 7:
			snprintf(vals[i], sizeof vals[i], "%s", spd_names[A.cfg.speed_mode]);
			break;
		case 8:
			snprintf(vals[i], sizeof vals[i], "%s", lyrics_size_label(A.cfg.lyrics_size));
			break;
		case 9:
			snprintf(vals[i], sizeof vals[i], "%s", kb_names[A.cfg.kb_default]);
			break;
		default:
			snprintf(vals[i], sizeof vals[i], "Очистить");
			break;
		}

		float vw = 0.0f;
		ui_font_measure(UI_FONT_SM_B, vals[i], &vw, NULL);
		const float min_pw = 108.0f;
		const float pw = (vw + 44.0f) < min_pw ? min_pw : (vw + 44.0f);
		pws[i] = pw;
		const float px = inner_x + inner_w - pw - 16.0f;
		const float py = ry + (row_h - ph) * 0.5f;

		uint32_t p_bg = 0x18FFFFFFu;
		uint32_t p_br = 0x26FFFFFFu;
		uint32_t p_fg = muted ? 0x70FFFFFFu : 0xE2FFFFFFu;
		if (is_danger) {
			p_bg = sel ? 0x38FB7185u : 0x1EFB7185u;
			p_br = sel ? 0xAAFB7185u : 0x44FB7185u;
			p_fg = sel ? 0xFFFFFFFFu : 0xFFFDA4AFu;
		} else if (i == 0 && on_hi) {
			p_bg = 0x3838BDF8u;
			p_br = 0x997DD3FCu;
			p_fg = 0xFFE0F2FEu;
		} else if (on_hi && !muted) {
			p_bg = 0x2EFED42Bu;
			p_br = 0x66FED42Bu;
			p_fg = UIM_AMBER;
		} else if (sel && !muted) {
			p_bg = A.cfg.winter ? 0x3038BDF8u : 0x28FFFFFFu;
			p_br = A.cfg.winter ? 0x777DD3FCu : 0x55FFFFFFu;
			p_fg = UIM_TEXT;
		}
		pfgs[i] = p_fg;
		ui_quad(px, py, pw, ph, 14.0f, 0.0f, p_bg);
		ui_rect_stroke(px, py, pw, ph, 14.0f, 1.0f, p_br);
	}

	// Batch 2: all titles, descriptions, and pill labels in one font_tex run.
	for (int i = i0; i <= i1; i++) {
		const float ry = list_top + (float)i * step - AN.settings_list.scroll_y;
		const int sel = !A.nav_focus && (i == A.settings_sel);
		const int muted = (i == 1 || i == 2) && !A.cfg.winter;
		const int is_action = (i == 10);
		const uint32_t tcol = muted ? 0x88E5E7EBu : (sel ? UIM_TEXT : 0xE6FFFFFFu);
		const uint32_t dcol = muted ? 0x50CBD5E1u : (A.cfg.winter ? 0x94BFD8EEu : UIM_TEXT_DIM);
		ui_font_draw(UI_FONT_MD, inner_x + 38.0f, ry + 2.5f, tcol, titles[i]);
		ui_font_draw_ellipsis(UI_FONT_XS, inner_x + 38.0f, ry + 21.5f, inner_w - 280.0f, dcol, descs[i]);

		const float pw = pws[i];
		const float px = inner_x + inner_w - pw - 16.0f;
		const float py = ry + (row_h - ph) * 0.5f;
		text_centered_in(UI_FONT_SM_B, px, pw, text_cy(UI_FONT_SM_B, py, ph) - 0.5f, pfgs[i], vals[i]);
		if (sel && !is_action) {
			text_right_at(UI_FONT_XS, px + pw - 9.0f, text_cy(UI_FONT_XS, py, ph) - 0.5f, 0x99FFFFFFu, ">");
		}
	}
	ui_clip_pop();

	static const HintPair hints[] = {
		{ "←", "Меню" },
		{ "↑↓", "Выбор" },
		{ "A / →", "Изменить" },
		{ "X", "Сбросить" },
		{ "B", "Главная" },
	};
	draw_hint_row(panel_x, panel_w, panel_bottom - 18.0f, hints, 5);
	anim_panel_pop();

	ui_rect_stroke(panel_x, panel_y, panel_w, panel_h, 16.0f, 1.0f, panel_border_col());
	draw_winter_panel_trim(panel_x, panel_y, panel_w, 16.0f, 1, 1, 606u);
	draw_toast(panel_x, panel_y, panel_w);
	draw_player_bar(w, h);
}

static void draw_keyboard(uint32_t w, uint32_t h)
{
	const float vis = anim_ease_out(AN.kb_vis);
	if (vis <= 0.005f)
		return;
	const float fw = (float)w;
	const float fh = (float)h;

	// Soft dark scrim keeping the underlying player/sidebar softly visible.
	ui_quad(0.0f, 0.0f, fw, fh, 0.0f, 0.0f, ui_with_alpha(0x00060609u, (uint32_t)(0xCC * vis)));
	ui_xform_push(0.0f, (1.0f - vis) * 28.0f, vis);

	const float card_w = 984.0f;
	const float card_h = 468.0f;
	const float card_x = (fw - card_w) * 0.5f;
	const float card_y = 112.0f;
	ui_grad_v(card_x, card_y, card_w, card_h, 20.0f, A.cfg.winter ? 0xFF121E34u : 0xFF1B1B22,
		A.cfg.winter ? 0xFF0A1120u : 0xFF111116);
	ui_grad_v(card_x, card_y, card_w, 120.0f, 20.0f, A.cfg.winter ? 0x2238BDF8u : 0x1AFED42B,
		A.cfg.winter ? 0x00121E34u : 0x001B1B22);
	ui_rect_stroke(card_x, card_y, card_w, card_h, 20.0f, 1.5f, A.cfg.winter ? 0x48BAE6FDu : 0x2AFFFFFF);
	draw_winter_panel_trim(card_x, card_y, card_w, 20.0f, 0, 1, 777u);

	const float pad = 24.0f;
	const float grid_x = card_x + pad;
	const float grid_w = card_w - pad * 2.0f;

	// Header: title on the left, live RU / EN / 123 layout pill on the right.
	ui_font_draw(UI_FONT_LG, grid_x, card_y + 18.0f, UIM_TEXT,
		KB.title[0] ? KB.title : "Поиск по Яндекс Музыке");
	const char *const badge = KB.layout == KB_RU ? "RU · ЙЦУКЕН"
		: (KB.layout == KB_EN ? "EN · QWERTY" : "Символы");
	float btw = 0.0f;
	float ltw = 0.0f;
	ui_font_measure(UI_FONT_SM_B, badge, &btw, NULL);
	ui_font_measure(UI_FONT_XS, "LT", &ltw, NULL);
	const float cap_w = ltw + 10.0f < 20.0f ? 20.0f : ltw + 10.0f;
	const float bw = 7.0f + cap_w + 8.0f + btw + 12.0f;
	const float bx = grid_x + grid_w - bw;
	const float by = card_y + 16.0f;
	ui_quad(bx, by, bw, 28.0f, 14.0f, 0.0f, 0xFF23232C);
	ui_rect_stroke(bx, by, bw, 28.0f, 14.0f, 1.0f, 0x38FED42B);
	const float drawn_cap = draw_inline_cap(bx + 7.0f, by + 14.0f, "LT", 0);
	ui_font_draw(UI_FONT_SM_B, bx + 7.0f + drawn_cap + 8.0f, text_cy(UI_FONT_SM_B, by, 28.0f) - 0.5f, UIM_AMBER,
		badge);

	// Text input box with left-scrolling clip and blinking amber caret.
	const float fx = grid_x;
	const float fy = card_y + 56.0f;
	const float fw_box = grid_w;
	const float fh_box = 52.0f;
	ui_quad(fx, fy, fw_box, fh_box, 14.0f, 0.0f, 0xFF0D0D11);
	ui_rect_stroke(fx, fy, fw_box, fh_box, 14.0f, 1.5f, 0xCCFED42B);
	ui_icon(UI_ICON_SEARCH, fx + 18.0f, fy + 16.0f, 20.0f, UIM_AMBER);

	const float clear_w = KB.len > 0 ? draw_hint_item_ex(0.0f, 0.0f, "RT", "Сброс", 1, 0) : 0.0f;
	const float text_l = fx + 50.0f;
	const float text_r = fx + fw_box - (KB.len > 0 ? (clear_w + 30.0f) : 20.0f);
	const float text_w = text_r - text_l;
	const float text_y = text_cy(UI_FONT_LG, fy, fh_box) - 0.5f;
	const int caret_on = fmod(fmax(0.0, A.now - KB.caret_reset_at), 1.0) < 0.55;

	ui_clip_push((int32_t)text_l - 2, (int32_t)fy + 4, (int32_t)text_w + 8, (int32_t)fh_box - 8);
	if (KB.len == 0) {
		ui_font_draw(UI_FONT_MD, text_l + 6.0f, text_cy(UI_FONT_MD, fy, fh_box) - 0.5f, UIM_TEXT_DIM,
			"Название трека или исполнитель…");
		if (caret_on)
			ui_quad(text_l, fy + 14.0f, 2.5f, 24.0f, 1.0f, 0.0f, UIM_AMBER);
	} else {
		float measured = 0.0f;
		ui_font_measure(UI_FONT_LG, KB.buf, &measured, NULL);
		const float shift_x = measured > text_w - 6.0f ? (measured - (text_w - 6.0f)) : 0.0f;
		ui_font_draw(UI_FONT_LG, text_l - shift_x, text_y, UIM_TEXT, KB.buf);
		if (caret_on)
			ui_quad(text_l + measured - shift_x + 2.0f, fy + 14.0f, 2.5f, 24.0f, 1.0f, 0.0f, UIM_AMBER);
	}
	ui_clip_pop();

	if (KB.len > 0)
		draw_hint_item_ex(fx + fw_box - clear_w - 16.0f, fy + fh_box * 0.5f, "RT", "Сброс", 1, 1);

	// 5-row keyboard grid with smoothly sliding amber focus keycap.
	static const float row_h[KB_ROWS] = { 48.0f, 52.0f, 52.0f, 52.0f, 50.0f };
	float fx_c = grid_x, fy_c = card_y + 124.0f, fw_c = 60.0f, fh_c = row_h[0];
	float ry = card_y + 124.0f;
	for (int r = 0; r < KB_ROWS; r++) {
		KbCell cells[KB_MAX_COLS];
		const int n = kb_build_row(KB.layout, KB.shift, r, grid_x, grid_w, cells);
		const float kh = row_h[r];
		for (int c = 0; c < n; c++) {
			const KbCell *const cell = &cells[c];
			const int is_submit = cell->act == KACT_SUBMIT;
			const int is_special = cell->act != KACT_CHAR;
			const int shift_on = cell->act == KACT_SHIFT && KB.shift;
			uint32_t bg = is_special ? 0xFF282834u : 0xFF1F1F27u;
			uint32_t border = 0x16FFFFFFu;
			if (shift_on) {
				bg = 0x42FED42Bu;
				border = 0x99FED42Bu;
			} else if (is_submit) {
				bg = 0x3AFED42Bu;
				border = 0xAAFED42Bu;
			}
			ui_quad(cell->x, ry, cell->w, kh, 10.0f, 0.0f, bg);
			ui_rect_stroke(cell->x, ry, cell->w, kh, 10.0f, 1.0f, border);
			if (r == KB.row && c == KB.col) {
				fx_c = cell->x;
				fy_c = ry;
				fw_c = cell->w;
				fh_c = kh;
			}
		}
		ry += kh + 7.0f;
	}
	if (!AN.kb_cur_init) {
		AN.kb_cur_init = 1;
		AN.kb_x = fx_c;
		AN.kb_y = fy_c;
		AN.kb_w = fw_c;
		AN.kb_h = fh_c;
		AN.kb_xv = AN.kb_yv = AN.kb_wv = AN.kb_hv = 0.0f;
	} else {
		anim_spring(&AN.kb_x, &AN.kb_xv, fx_c, 0.048f, 0.15f);
		anim_spring(&AN.kb_y, &AN.kb_yv, fy_c, 0.048f, 0.15f);
		anim_spring(&AN.kb_w, &AN.kb_wv, fw_c, 0.048f, 0.15f);
		anim_spring(&AN.kb_h, &AN.kb_hv, fh_c, 0.048f, 0.15f);
	}
	ui_quad(AN.kb_x, AN.kb_y, AN.kb_w, AN.kb_h, 10.0f, 0.0f, UIM_AMBER);
	ui_rect_stroke(AN.kb_x, AN.kb_y, AN.kb_w, AN.kb_h, 10.0f, 2.0f, 0xFFFFFFFFu);

	ry = card_y + 124.0f;
	for (int r = 0; r < KB_ROWS; r++) {
		KbCell cells[KB_MAX_COLS];
		const int n = kb_build_row(KB.layout, KB.shift, r, grid_x, grid_w, cells);
		const float kh = row_h[r];
		for (int c = 0; c < n; c++) {
			const KbCell *const cell = &cells[c];
			const int focused = (r == KB.row && c == KB.col);
			const int is_submit = cell->act == KACT_SUBMIT;
			const int is_special = cell->act != KACT_CHAR;
			const int shift_on = cell->act == KACT_SHIFT && KB.shift;
			uint32_t fg = is_special ? 0xFFE6E6ECu : UIM_TEXT;
			if (shift_on || is_submit)
				fg = UIM_AMBER;
			if (focused)
				fg = UIM_TEXT_DARK;
			if (is_submit) {
				float lw = 0.0f;
				ui_font_measure(UI_FONT_MD, cell->label, &lw, NULL);
				const float total_w = 16.0f + 8.0f + lw;
				const float sx = cell->x + (cell->w - total_w) * 0.5f;
				ui_icon(UI_ICON_SEARCH, sx, ry + (kh - 16.0f) * 0.5f, 16.0f, fg);
				ui_font_draw(UI_FONT_MD, sx + 24.0f, text_cy(UI_FONT_MD, ry, kh) - 0.5f, fg, cell->label);
			} else {
				const UiFontId font =
					(!is_special || (cell->act == KACT_BKSP && r == 0)) ? UI_FONT_LG : UI_FONT_SM_B;
				text_centered_in(font, cell->x, cell->w, text_cy(font, ry, kh) - 0.5f, fg, cell->label);
			}
		}
		ry += kh + 7.0f;
	}

	static const HintPair kb_hints[] = {
		{ "A", "Ввести" },
		{ "X", "Стереть" },
		{ "Y", "Пробел" },
		{ "LB/RB", "Язык" },
		{ "START", "Искать" },
		{ "B", "Отмена" },
	};
	draw_hint_row(card_x, card_w, card_y + card_h - 28.0f, kb_hints, 6);
	ui_xform_pop();
}

enum { LYR_MAX_WRAP = 1024, LYR_MAX_BREAKS = 64 };

typedef struct {
	int16_t line_idx;
	uint32_t off;
	uint16_t len;
	float y;
	float h;
	float w;
} LyricWrapRow;

typedef struct {
	int16_t prev_line; // -1 for intro before the first sung line
	int16_t next_line;
	int32_t start_ms;
	int32_t end_ms;
	float y;
	float h;
} LyricBreak;

static struct {
	uint32_t gen;
	float width;
	UiFontId font;
	float scale;
	int karaoke;
	float pad_y;
	int count;
	int break_count;
	float content_h;
	LyricWrapRow rows[LYR_MAX_WRAP];
	LyricBreak breaks[LYR_MAX_BREAKS];
} LYR_WRAP;

static int str_has_nonspace(const char *s, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		const unsigned char c = (unsigned char)s[i];
		if (c > 0x20u)
			return 1;
	}
	return 0;
}

static void lyrics_rebuild_wrap(float max_w, UiFontId font, float scale, int karaoke)
{
	LYR_WRAP.gen = A.lyrics_gen;
	LYR_WRAP.width = max_w;
	LYR_WRAP.font = font;
	LYR_WRAP.scale = scale;
	LYR_WRAP.karaoke = karaoke;
	LYR_WRAP.count = 0;
	LYR_WRAP.break_count = 0;
	LYR_WRAP.content_h = 0.0f;
	LYR_WRAP.pad_y = 0.0f;
	if (A.lyrics_state != 2 || A.lyrics.instrumental || A.lyrics.line_count <= 0)
		return;

	const float base_lh = ui_font_line_height(font) * scale;
	const float lh = base_lh + (karaoke ? 6.0f : 3.0f);
	const float para_gap = A.lyrics.synced ? fmaxf(12.0f, base_lh * (karaoke ? 0.56f : 0.48f))
										   : fmaxf(8.0f, base_lh * 0.28f);
	const float pad_y = A.lyrics.synced ? (karaoke ? 176.0f : 148.0f) : 20.0f;
	LYR_WRAP.pad_y = pad_y;
	float y = pad_y;
	int prev_nonempty = -1;
	int32_t pending_empty_ms = -1;
	char tmp[256];

	for (int i = 0; i < A.lyrics.line_count && LYR_WRAP.count < LYR_MAX_WRAP; i++) {
		const uint32_t base_off = A.lyrics.lines[i].offset;
		const char *const s = A.lyrics.pool + base_off;
		const size_t slen = strlen(s);
		if (slen == 0 || !str_has_nonspace(s, slen)) {
			if (A.lyrics.synced && prev_nonempty >= 0 && pending_empty_ms < 0)
				pending_empty_ms = A.lyrics.lines[i].time_ms;
			if (!A.lyrics.synced)
				y += fmaxf(14.0f, base_lh * 0.65f);
			continue;
		}
		if (A.lyrics.synced && LYR_WRAP.break_count < LYR_MAX_BREAKS) {
			const int32_t t_next = A.lyrics.lines[i].time_ms;
			if (prev_nonempty < 0) {
				if (t_next >= 2000) {
					LYR_WRAP.breaks[LYR_WRAP.break_count++] =
						(LyricBreak){ -1, (int16_t)i, 0, t_next, 18.0f, pad_y - 28.0f };
				}
			} else {
				const int32_t t_prev = A.lyrics.lines[prev_nonempty].time_ms;
				const int32_t gap = t_next - t_prev;
				int32_t start_ms = -1;
				if (pending_empty_ms > t_prev && (t_next - pending_empty_ms) >= 3500) {
					start_ms = pending_empty_ms < t_prev + 1000 ? t_prev + 1000 : pending_empty_ms;
				} else if (gap >= 10000) {
					start_ms = t_prev + 4000;
				}
				if (start_ms >= 0 && (t_next - start_ms) >= 3000) {
					const float slot_h = karaoke ? 76.0f : 64.0f;
					LYR_WRAP.breaks[LYR_WRAP.break_count++] =
						(LyricBreak){ (int16_t)prev_nonempty, (int16_t)i, start_ms, t_next, y, slot_h };
					y += slot_h + 6.0f;
				}
			}
		}
		pending_empty_ms = -1;
		prev_nonempty = i;

		size_t pos = 0;
		while (pos < slen && LYR_WRAP.count < LYR_MAX_WRAP) {
			while (pos < slen && s[pos] == ' ')
				pos++;
			if (pos >= slen)
				break;
			size_t cur = pos;
			size_t best_end = pos;
			size_t last_space = 0;
			int have_space = 0;
			while (cur < slen) {
				const unsigned char c = (unsigned char)s[cur];
				size_t step = 1;
				if ((c & 0xE0u) == 0xC0u && cur + 1 < slen)
					step = 2;
				else if ((c & 0xF0u) == 0xE0u && cur + 2 < slen)
					step = 3;
				else if ((c & 0xF8u) == 0xF0u && cur + 3 < slen)
					step = 4;
				const size_t next = cur + step;
				const size_t chunk = next - pos;
				if (chunk >= sizeof tmp)
					break;
				memcpy(tmp, s + pos, chunk);
				tmp[chunk] = '\0';
				const float tw = ui_font_measure_scaled(font, scale, tmp);
				if (tw > max_w && best_end > pos)
					break;
				best_end = next;
				if (c == ' ') {
					last_space = cur;
					have_space = 1;
				}
				cur = next;
			}
			size_t emit_end = best_end;
			if (emit_end < slen && have_space && last_space > pos)
				emit_end = last_space;
			size_t emit_len = emit_end - pos;
			while (emit_len > 0 && s[pos + emit_len - 1] == ' ')
				emit_len--;
			if (emit_len == 0) {
				pos = best_end > pos ? best_end : pos + 1;
				continue;
			}
			size_t clen = emit_len < sizeof tmp - 1u ? emit_len : sizeof tmp - 1u;
			memcpy(tmp, s + pos, clen);
			tmp[clen] = '\0';
			const float rw = ui_font_measure_scaled(font, scale, tmp);
			LYR_WRAP.rows[LYR_WRAP.count++] = (LyricWrapRow){
				(int16_t)i,
				base_off + (uint32_t)pos,
				(uint16_t)emit_len,
				y,
				lh,
				rw,
			};
			y += lh;
			pos = emit_end;
		}
		y += para_gap;
	}
	LYR_WRAP.content_h = y + pad_y;
}

// Minimalist "Wave Bloom" startup overlay (~3.0s), dissolving directly into the app's wave & UI.
static void draw_intro(uint32_t w, uint32_t h)
{
	if (!YM_STARTUP_ANIM || !A.cfg.animations || AN.intro_t >= 0.999f)
		return;
	const float fw = (float)w;
	const float fh = (float)h;
	const float cx = fw * 0.5f;
	const float cy = fh * 0.48f;
	const float t_s = AN.intro_t * INTRO_DUR_S;
	const uint32_t accent = A.cfg.winter ? 0x007DD3FCu : 0x00FED42Bu;

	// Scrim holds opaque dark canvas while emblem blooms and breathes, then smoothly reveals the UI underneath.
	const float bg_out = anim_ease_out(intro_prog(2.15f, 2.90f));
	const float bg_a = 1.0f - bg_out;
	if (bg_a <= 0.004f)
		return;
	const uint32_t top_col = A.cfg.winter ? 0x00070D19u : 0x00070709u;
	const uint32_t bot_col = A.cfg.winter ? 0x000C1628u : 0x000F0F13u;
	ui_grad_v(0.0f, 0.0f, fw, fh, 0.0f, ui_with_alpha(top_col, (uint32_t)(255.0f * bg_a)),
		ui_with_alpha(bot_col, (uint32_t)(255.0f * bg_a)));

	// Ambient wave aura bloom expanding gently during the hold and pushing outward as the overlay exits.
	const float aura_in = anim_ease_out4(intro_prog(0.08f, 1.25f));
	const float aura_exit = anim_ease_out(intro_prog(2.05f, 2.92f));
	const float aura_a = aura_in * (1.0f - aura_exit);
	if (aura_a > 0.01f) {
		const float breath = 1.0f + 0.035f * sinf(t_s * 3.1f) * aura_in * (1.0f - aura_exit);
		const float aura_scale = (0.22f + 1.02f * aura_in) * breath + 0.62f * aura_exit;
		ui_xform_push(0.0f, 0.0f, aura_a * 0.96f);
		draw_wave_aura(cx, cy - 10.0f, aura_scale, 1);
		ui_xform_pop();
	}

	// Three thin sound-wave ripple rings pulsing out from the starburst emblem across the 3s hold.
	for (int r = 0; r < 3; r++) {
		const float rp = intro_prog(0.15f + (float)r * 0.36f, 1.65f + (float)r * 0.36f);
		if (rp <= 0.002f || rp >= 0.998f)
			continue;
		const float re = anim_ease_out4(rp);
		const float rad = (36.0f + (float)r * 10.0f) + re * (260.0f + (float)r * 45.0f);
		const float ra = sinf(rp * 3.14159265f) * (1.0f - rp * 0.68f) * bg_a * (r == 0 ? 0.50f : (r == 1 ? 0.36f : 0.24f));
		const uint32_t rcol = (r == 1) ? (A.cfg.winter ? 0x00BAE6FDu : 0x00FF7A5Au) : accent;
		ui_rect_stroke(cx - rad, cy - 24.0f - rad, rad * 2.0f, rad * 2.0f, rad, 2.2f - 1.4f * re,
			ui_with_alpha(rcol, (uint32_t)(255.0f * ra)));
	}

	// Official Yandex Music starburst mark: pop with gentle twist into canonical angle, subtle breath, then lift out.
	const float mark_in = intro_prog(0.18f, 0.92f);
	const float mark_out = anim_ease_out(intro_prog(2.05f, 2.75f));
	const float mark_a = anim_ease_out(intro_prog(0.12f, 0.42f)) * (1.0f - mark_out);
	if (mark_a > 0.01f) {
		const float pop = anim_ease_back(mark_in);
		const float hold_breath = 1.0f + 0.024f * sinf((t_s - 0.92f) * 3.6f) * intro_prog(0.92f, 1.30f) * (1.0f - mark_out);
		const float sz = (14.0f + 66.0f * pop * hold_breath) * (1.0f + 0.16f * mark_out);
		const float ang = (1.0f - anim_ease_out4(mark_in)) * (-0.42f) + mark_out * 0.08f;
		const float my = cy - 30.0f - mark_out * 16.0f;
		ui_glow(cx, my, sz * 1.75f, sz * 1.75f,
			ui_with_alpha(accent, (uint32_t)(108.0f * mark_a)), 1);
		ui_icon_rot(UI_ICON_STARBURST, cx, my, sz, ang, ui_with_alpha(accent, (uint32_t)(255.0f * mark_a)));
	}

	// Wordmark "Яндекс Музыка" + pill "360" + subtle "XBOX 360" caption.
	const float txt_in = anim_ease_out4(intro_prog(0.58f, 1.22f));
	const float txt_out = anim_ease_out(intro_prog(2.05f, 2.68f));
	const float txt_a = txt_in * (1.0f - txt_out);
	if (txt_a > 0.01f) {
		const float ty = cy + 30.0f + (1.0f - txt_in) * 18.0f - txt_out * 12.0f;
		const char *const brand = "Яндекс Музыка";
		float bw = 0.0f;
		ui_font_measure(UI_FONT_XL, brand, &bw, NULL);
		const float lh = ui_font_line_height(UI_FONT_XL);
		const float pill_w = 44.0f;
		const float pill_h = 22.0f;
		const float gap = 11.0f;
		const float bx = cx - (bw + gap + pill_w) * 0.5f;
		ui_font_draw(UI_FONT_XL, bx, ty, ui_with_alpha(0x00FFFFFFu, (uint32_t)(252.0f * txt_a)), brand);
		const float px = bx + bw + gap;
		const float py = ty + (lh - pill_h) * 0.5f + 1.0f;
		ui_quad(px, py, pill_w, pill_h, pill_h * 0.5f, 0.0f,
			ui_with_alpha(A.cfg.winter ? 0x0038BDF8u : 0x00FED42Bu, (uint32_t)(240.0f * txt_a)));
		text_centered_in(UI_FONT_XS, px, pill_w, text_cy(UI_FONT_XS, py, pill_h) - 0.5f,
			ui_with_alpha(0x000A0A0Cu, (uint32_t)(255.0f * txt_a)), "360");

		const float sub_a = anim_ease_out(intro_prog(0.85f, 1.40f)) * (1.0f - txt_out);
		if (sub_a > 0.01f) {
			text_centered_in(UI_FONT_XS, cx - 160.0f, 320.0f, ty + lh + 8.0f,
				ui_with_alpha(0x00FFFFFFu, (uint32_t)(138.0f * sub_a)), "XBOX 360");
		}
	}
}

static void draw_theme_preview(float px, float py, float pw, float ph, int winter, float sel_t)
{
	const float t = winter_time();
	const uint32_t acc = winter ? 0xFF7DD3FCu : UIM_AMBER;

	if (winter)
		ui_grad_v(px, py, pw, ph, 12.0f, 0xFF050B16u, 0xFF0A1426u);
	else
		ui_quad(px, py, pw, ph, 12.0f, 0.0f, UIM_BG);

	ui_clip_push((int32_t)(px + 1.0f), (int32_t)(py + 1.0f), (int32_t)(pw - 2.0f), (int32_t)(ph - 2.0f));
	if (winter) {
		const float drift = 12.0f * sinf(t * 0.45f);
		ui_glow(px + pw * 0.25f + drift, py + 24.0f, 110.0f, 52.0f, 0x2638BDF8u, 1);
		ui_glow(px + pw * 0.68f - drift * 0.7f, py + 18.0f, 120.0f, 48.0f, 0x202DD4BFu, 1);
		ui_glow(px + pw - 36.0f, py + ph * 0.42f, 88.0f, 54.0f, 0x1C818CF8u, 1);
		for (int s = 0; s < 9; s++) {
			const uint32_t sd = 8101u + (uint32_t)s * 1307u;
			const float sx = px + 10.0f + winter_hash(sd) * (pw - 20.0f);
			const float sy = py + 8.0f + winter_hash(sd + 1u) * (ph * 0.46f);
			const float phs = winter_hash(sd + 2u) * 6.283f;
			const uint32_t a = (uint32_t)(0x2C + 0x58 * (0.5f + 0.5f * sinf(t * 2.1f + phs)));
			ui_quad(sx, sy, 2.0f, 2.0f, 1.0f, 0.0f, (a << 24) | 0xE6F4FFu);
		}
	}

	// Mini sidebar.
	const float sx = px + 6.0f;
	const float sy = py + 6.0f;
	ui_icon(UI_ICON_STARBURST_40, sx + 5.0f, sy + 5.0f, 14.0f, UIM_AMBER);
	ui_quad(sx + 23.0f, sy + 7.5f, 19.0f, 2.8f, 1.4f, 0.0f, 0xDCFED42Bu);
	ui_quad(sx + 23.0f, sy + 12.5f, 23.0f, 2.8f, 1.4f, 0.0f, 0xBCFED42Bu);
	if (winter)
		draw_snowflake_mark(sx + 45.0f, sy + 7.5f, 2.6f, 0xB8BAE6FDu);
	for (int k = 0; k < 4; k++) {
		const float ky = sy + 27.0f + (float)k * 14.0f;
		if (k == 0)
			ui_quad(sx + 2.0f, ky - 2.0f, 46.0f, 10.0f, 4.0f, 0.0f, winter ? 0x2C38BDF8u : 0x1EFFFFFFu);
		ui_quad(sx + 6.0f, ky + 0.5f, 5.0f, 5.0f, 2.5f, 0.0f, k == 0 ? acc : 0x48FFFFFFu);
		const float lw = k == 0 ? 24.0f : (k == 1 ? 28.0f : (k == 2 ? 20.0f : 22.0f));
		ui_quad(sx + 14.0f, ky + 1.5f, lw, 3.0f, 1.5f, 0.0f, k == 0 ? 0xE6FFFFFFu : 0x3EFFFFFFu);
	}

	// Mini main panel.
	const float mx = px + 60.0f;
	const float my = py + 7.0f;
	const float mw = pw - 67.0f;
	const float mh = ph - 38.0f;
	ui_grad_v(mx, my, mw, mh, 9.0f, winter ? 0xFF0E182Bu : UIM_PANEL_TOP, winter ? 0xFF0A111Fu : UIM_PANEL);
	ui_clip_push((int32_t)(mx + 1.0f), (int32_t)(my + 1.0f), (int32_t)(mw - 2.0f), (int32_t)(mh - 2.0f));
	if (winter) {
		ui_grad_v(mx, my, mw, 48.0f, 8.0f, 0x3238BDF8u, 0x000A111Fu);
		draw_wave_aura(mx + mw * 0.5f, my + 27.0f, 0.19f, sel_t > 0.5f);
		ui_glow(mx + mw * 0.5f, my + 27.0f, 64.0f, 34.0f, 0x2238BDF8u, 1);
	} else {
		draw_wave_aura(mx + mw * 0.5f, my + 27.0f, 0.21f, sel_t > 0.5f);
	}
	ui_clip_pop();

	// Mini "My Wave" play button pill.
	const float wpw = 66.0f;
	const float wph = 18.0f;
	const float wpx = mx + (mw - wpw) * 0.5f;
	const float wpy = my + 19.0f;
	ui_quad(wpx, wpy, wpw, wph, 9.0f, 0.0f, 0xA8111115u);
	ui_rect_stroke(wpx, wpy, wpw, wph, 9.0f, 0.8f, winter ? 0x4C7DD3FCu : 0x44FED42Bu);
	ui_quad(wpx + 4.0f, wpy + 3.0f, 12.0f, 12.0f, 6.0f, 0.0f, UIM_AMBER);
	ui_icon(UI_ICON_PLAY, wpx + 6.5f, wpy + 5.5f, 7.0f, UIM_TEXT_DARK);
	ui_quad(wpx + 20.0f, wpy + 7.2f, 36.0f, 3.6f, 1.8f, 0.0f, 0xF0FFFFFFu);

	// Mini shortcut cards row.
	const float cgap = 6.0f;
	const float cw = (mw - 16.0f - cgap * 2.0f) / 3.0f;
	const float ch = 26.0f;
	const float cy = my + mh - ch - 7.0f;
	static const uint32_t dark_cards[3] = { 0xFF28191Du, 0xFF1C1E2Bu, 0xFF1F1F24u };
	static const uint32_t wint_cards[3] = { 0xFF18243Cu, 0xFF132640u, 0xFF15253Bu };
	static const uint32_t card_dots[3] = { UIM_HEART, 0xFF818CF8u, 0xFFD4D4D8u };
	for (int c = 0; c < 3; c++) {
		const float cx = mx + 8.0f + (float)c * (cw + cgap);
		ui_quad(cx, cy, cw, ch, 5.0f, 0.0f, winter ? wint_cards[c] : dark_cards[c]);
		ui_rect_stroke(cx, cy, cw, ch, 5.0f, 0.7f, winter ? 0x26BAE6FDu : 0x16FFFFFFu);
		ui_quad(cx + 6.0f, cy + 6.0f, 6.0f, 6.0f, 3.0f, 0.0f, card_dots[c]);
		ui_quad(cx + 6.0f, cy + 16.0f, cw * 0.56f, 2.8f, 1.4f, 0.0f, 0xB8FFFFFFu);
	}
	ui_rect_stroke(mx, my, mw, mh, 9.0f, 1.0f, winter ? 0x4CBAE6FDu : UIM_BORDER);

	if (winter) {
		// Mini twinkling garland along top of mini-panel & sidebar (always drawn regardless of A.cfg.winter).
		static const uint32_t bulbs[5] = { 0xFED42Bu, 0xFB7185u, 0x38BDF8u, 0x34D399u, 0xFEF3C7u };
		const int nb = 7;
		for (int b = 0; b < nb; b++) {
			const float u = (float)b / (float)(nb - 1);
			const float ps = fmodf(u * 2.0f, 1.0f);
			const float bx = mx + 12.0f + u * (mw - 24.0f);
			const float by = my + 2.5f + 4.0f * ps * (1.0f - ps) * 3.8f;
			const uint32_t rgb = bulbs[b % 5];
			const float pulse = 0.50f + 0.50f * (0.5f + 0.5f * sinf(t * 2.4f + (float)b * 1.4f));
			ui_glow(bx, by, 9.0f, 9.0f, ((uint32_t)(0x48 * pulse) << 24) | rgb, 1);
			ui_quad(bx - 1.5f, by - 1.5f, 3.0f, 3.5f, 1.5f, 0.0f, ((uint32_t)(0xB0 + 0x4A * pulse) << 24) | rgb);
		}
		// Mini snowdrift crest along the top edge of the mini-panel.
		ui_quad(mx + 6.0f, my - 1.2f, mw - 12.0f, 3.2f, 1.6f, 0.0f, 0xE6D8F0FFu);
		ui_quad(mx + 12.0f, my - 2.6f, 44.0f, 4.0f, 2.0f, 0.0f, 0xF6FFFFFFu);
		ui_quad(mx + 74.0f, my - 3.0f, 58.0f, 4.6f, 2.3f, 0.0f, 0xF8FFFFFFu);
		ui_quad(mx + 150.0f, my - 2.5f, 48.0f, 3.8f, 1.9f, 0.0f, 0xF4FFFFFFu);
	}

	// Mini floating player bar.
	const float bx = px + 6.0f;
	const float by = py + ph - 25.0f;
	const float bw = pw - 12.0f;
	const float bh = 19.0f;
	ui_grad_v(bx, by, bw, bh, 6.0f, winter ? 0xFF14243Eu : UIM_BAR, winter ? 0xFF0E1A2Fu : UIM_BAR_DARK);
	ui_quad(bx + 5.0f, by + 4.0f, 11.0f, 11.0f, 3.0f, 0.0f, winter ? 0xFF284B78u : 0xFF3A3042u);
	ui_quad(bx + 20.0f, by + 5.5f, 42.0f, 3.0f, 1.5f, 0.0f, 0xD8FFFFFFu);
	ui_quad(bx + 20.0f, by + 10.5f, 28.0f, 2.6f, 1.3f, 0.0f, 0x5AFFFFFFu);
	ui_quad(bx + bw * 0.5f - 5.0f, by + 4.5f, 10.0f, 10.0f, 5.0f, 0.0f, UIM_TEXT);
	ui_quad(bx + bw - 66.0f, by + 8.3f, 58.0f, 2.4f, 1.2f, 0.0f, 0x22FFFFFFu);
	ui_quad(bx + bw - 66.0f, by + 8.3f, 34.0f, 2.4f, 1.2f, 0.0f, acc);
	ui_rect_stroke(bx, by, bw, bh, 6.0f, 0.8f, winter ? 0x30BAE6FDu : 0x18FFFFFFu);

	if (winter) {
		// Gentle standalone falling snowflakes inside the preview card.
		for (int f = 0; f < 16; f++) {
			const uint32_t sd = 4300u + (uint32_t)f * 7919u;
			const float rx = winter_hash(sd + 1u);
			const float ry = winter_hash(sd + 2u);
			const float dp = 0.45f + 0.55f * winter_hash(sd + 3u);
			const float fy_n = fmodf(ry + t * (0.14f + 0.16f * dp), 1.0f);
			const float fx = px + 8.0f + fmodf(rx * (pw - 16.0f) + t * (6.0f * dp) + sinf(t * 1.4f + (float)f) * 5.0f +
				(pw - 16.0f), pw - 16.0f);
			const float fy = py + 4.0f + fy_n * (ph - 8.0f);
			float edge = 1.0f;
			if (fy_n < 0.12f)
				edge = fy_n / 0.12f;
			else if (fy_n > 0.88f)
				edge = (1.0f - fy_n) / 0.12f;
			const float sz = 1.8f + 1.8f * dp;
			const uint32_t a = (uint32_t)((110.0f + 115.0f * dp) * edge);
			ui_quad(fx, fy, sz, sz, sz * 0.5f, 0.0f, (a << 24) | 0xF0F9FFu);
		}
	}
	ui_clip_pop();
	ui_rect_stroke(px, py, pw, ph, 12.0f, 1.0f, winter ? 0x3CBAE6FDu : 0x22FFFFFFu);
}

// First-run theme selector (dark vs winter) with live preview on the background shell.
static void draw_theme_pick(uint32_t w, uint32_t h)
{
	const float vis = anim_ease_out(AN.theme_pick_vis);
	if (vis <= 0.005f)
		return;
	const float fw = (float)w;
	const float fh = (float)h;
	const float pos = AN.theme_pick_pos < 0.0f ? 0.0f : (AN.theme_pick_pos > 1.0f ? 1.0f : AN.theme_pick_pos);
	const uint32_t accent = ui_lerp_argb(UIM_AMBER, 0xFF38BDF8u, pos);
	const uint32_t accent_rgb = accent & 0x00FFFFFFu;

	// Soft dim scrim so the live background theme switch remains clearly visible.
	ui_quad(0.0f, 0.0f, fw, fh, 0.0f, 0.0f, ui_with_alpha(0x0003050Au, (uint32_t)(148.0f * vis)));

	const float card_w = 704.0f;
	const float card_h = 416.0f;
	const float card_x = (fw - card_w) * 0.5f;
	const float card_y = (fh - card_h) * 0.5f;

	ui_xform_push(0.0f, (1.0f - vis) * 20.0f, vis);
	ui_quad(card_x + 4.0f, card_y + 14.0f, card_w - 8.0f, card_h, 24.0f, 28.0f, 0x9A000000u);
	ui_grad_v(card_x, card_y, card_w, card_h, 24.0f, ui_lerp_argb(0xFF1A1A1Fu, 0xFF0F1D34u, pos),
		ui_lerp_argb(0xFF121216u, 0xFF0A1222u, pos));
	ui_grad_v(card_x, card_y, card_w, 136.0f, 24.0f, ui_with_alpha(accent_rgb, 0x28u), ui_with_alpha(accent_rgb, 0x00u));
	ui_rect_stroke(card_x, card_y, card_w, card_h, 24.0f, 1.4f,
		ui_with_alpha(ui_lerp_argb(0xFFFFFFFFu, 0xFFBAE6FDu, pos), 0x30u));
	draw_winter_panel_trim(card_x, card_y, card_w, 24.0f, 0, 0, 777u);

	// Centered brand mark + title.
	const float mid_x = card_x + card_w * 0.5f;
	ui_glow(mid_x, card_y + 44.0f, 44.0f, 44.0f, ui_with_alpha(accent_rgb, 0x30u), 1);
	ui_icon(UI_ICON_STARBURST_40, mid_x - 20.0f, card_y + 24.0f, 40.0f, UIM_AMBER);
	text_centered_in(UI_FONT_LG, card_x, card_w, card_y + 72.0f, UIM_TEXT, "Выберите тему");
	text_centered_in(UI_FONT_SM, card_x, card_w, card_y + 102.0f, UIM_TEXT_SUB, "Всегда можно изменить в Настройках");

	// Two side-by-side live theme cards.
	const float ix = card_x + 34.0f;
	const float iw = card_w - 68.0f;
	const float gap = 24.0f;
	const float tile_w = (iw - gap) * 0.5f;
	const float tile_h = 212.0f;
	const float tile_y = card_y + 136.0f;

	for (int i = 0; i < 2; i++) {
		const float sel_t = i == 0 ? (1.0f - pos) : pos;
		const float tx = ix + (float)i * (tile_w + gap);
		const float ty = tile_y - 3.0f * sel_t;
		const uint32_t t_col = i == 0 ? UIM_AMBER : 0xFF38BDF8u;
		const uint32_t t_rgb = t_col & 0x00FFFFFFu;

		if (sel_t > 0.02f)
			ui_quad(tx - 2.0f, ty - 2.0f, tile_w + 4.0f, tile_h + 4.0f, 20.0f, 18.0f,
				ui_with_alpha(t_rgb, (uint32_t)(0x44 * sel_t)));

		const uint32_t bg_idle = i == 0 ? 0xFF17171Bu : 0xFF101C30u;
		const uint32_t bg_hi = i == 0 ? 0xFF222228u : 0xFF162946u;
		ui_quad(tx, ty, tile_w, tile_h, 18.0f, 0.0f, ui_lerp_argb(bg_idle, bg_hi, sel_t));

		draw_theme_preview(tx + 10.0f, ty + 10.0f, tile_w - 20.0f, 134.0f, i, sel_t);

		ui_font_draw(UI_FONT_MD, tx + 16.0f, ty + 154.0f, ui_lerp_argb(0xCCFFFFFFu, UIM_TEXT, sel_t),
			i == 0 ? "Тёмная" : "Зимняя");
		ui_font_draw_ellipsis(UI_FONT_XS, tx + 16.0f, ty + 179.0f, tile_w - 32.0f,
			ui_lerp_argb(UIM_TEXT_DIM, UIM_TEXT_SUB, sel_t),
			i == 0 ? "Классическая с жёлтым акцентом" : "Снег, сияние и гирлянда");

		// Radio indicator dot.
		const float rx = tx + tile_w - 34.0f;
		const float ry = ty + 155.0f;
		if (sel_t > 0.02f) {
			ui_quad(rx, ry, 18.0f, 18.0f, 9.0f, 0.0f, ui_with_alpha(t_rgb, (uint32_t)(255.0f * sel_t)));
			ui_quad(rx + 5.0f, ry + 5.0f, 8.0f, 8.0f, 4.0f, 0.0f, ui_with_alpha(UIM_TEXT_DARK, (uint32_t)(255.0f * sel_t)));
		}
		ui_rect_stroke(rx, ry, 18.0f, 18.0f, 9.0f, 1.5f, ui_lerp_argb(0x48FFFFFFu, t_col, sel_t));
		ui_rect_stroke(tx, ty, tile_w, tile_h, 18.0f, 1.2f + 1.2f * sel_t, ui_lerp_argb(0x22FFFFFFu, t_col, sel_t));
	}

	static const HintPair hints[] = {
		{ "←→", "Выбор" },
		{ "A", "Применить" },
		{ "B", "Пропустить" },
	};
	draw_hint_row(card_x, card_w, card_y + card_h - 30.0f, hints, 3);
	ui_xform_pop();
}

static void draw_y_hold_indicator(uint32_t w, uint32_t h)
{
	(void)h;
	if (!A.y_hold_active || A.y_hold_fired)
		return;
	const double held = A.now - A.y_hold_start;
	if (held < 0.16)
		return;
	float frac = (float)(held / 1.0);
	if (frac > 1.0f)
		frac = 1.0f;
	float fade = (float)((held - 0.16) / 0.14);
	if (fade > 1.0f)
		fade = 1.0f;
	const int cur_dis = A.disliked_ids.valid ? disliked_ids_has(A.y_hold_track.id) : A.y_hold_track.disliked;
	const char *const label = cur_dis ? "Удерживайте Y — вернуть трек" : "Удерживайте Y — не рекомендовать";
	float tw = 0.0f;
	ui_font_measure(UI_FONT_SM_B, label, &tw, NULL);
	const float pill_w = tw + 48.0f;
	const float pill_h = 40.0f;
	const float panel_x = (float)SIDEBAR_W;
	const float panel_y = (float)SHELL_PAD;
	const float panel_w = (float)w - panel_x - (float)SHELL_PAD;
	const float px = panel_x + panel_w - pill_w - 20.0f;
	const float py = panel_y + 18.0f;
	const uint32_t acc = cur_dis ? 0xFF7DD3FCu : 0xFFFB7185u;
	ui_quad(px, py + 2.0f, pill_w, pill_h, 16.0f, 12.0f, ui_with_alpha(0x00000000u, (uint32_t)(0x78 * fade)));
	ui_quad(px, py, pill_w, pill_h, 16.0f, 0.0f, ui_with_alpha(0x001E1E24u, (uint32_t)(0xF4 * fade)));
	ui_rect_stroke(px, py, pill_w, pill_h, 16.0f, 1.2f, ui_with_alpha(acc, (uint32_t)(0x88 * fade)));
	draw_dislike_mark(px + 20.0f, py + 17.5f, 6.5f, ui_with_alpha(acc, (uint32_t)(0xFF * fade)));
	ui_font_draw(UI_FONT_SM_B, px + 34.0f, text_cy(UI_FONT_SM_B, py + 2.0f, 30.0f) - 0.5f,
		ui_with_alpha(UIM_TEXT, (uint32_t)(0xFF * fade)), label);
	const float bar_x = px + 14.0f;
	const float bar_y = py + pill_h - 7.0f;
	const float bar_w = pill_w - 28.0f;
	ui_quad(bar_x, bar_y, bar_w, 3.0f, 1.5f, 0.0f, ui_with_alpha(0x00FFFFFFu, (uint32_t)(0x26 * fade)));
	const float fill_w = bar_w * frac;
	if (fill_w >= 2.0f)
		ui_quad(bar_x, bar_y, fill_w, 3.0f, 1.5f, 0.0f, ui_with_alpha(acc, (uint32_t)(0xFF * fade)));
}

static void draw_lyrics_countdown(const LyricBreak *b, int32_t pos_ms, float body_x, float body_w, float cy, float kt)
{
	const int32_t span = b->end_ms - b->start_ms;
	const int32_t rem = b->end_ms - pos_ms;
	if (span <= 0 || rem <= 0)
		return;
	float prog = (float)(pos_ms - b->start_ms) / (float)span;
	if (prog < 0.0f)
		prog = 0.0f;
	if (prog > 1.0f)
		prog = 1.0f;
	const float fade_in = b->prev_line < 0 ? 1.0f : fminf(1.0f, (float)(pos_ms - b->start_ms) / 360.0f);
	const float fade_out = fminf(1.0f, (float)rem / 220.0f);
	const float alpha = fade_in * fade_out;
	if (alpha <= 0.01f)
		return;

	const int sec_left = (int)((rem + 999) / 1000);
	const int in_final = rem <= 3000;
	const uint32_t accent = A.cfg.winter ? 0x007DD3FCu : 0x00FED42Bu;
	const float t = (float)fmod((double)frame_no / 60.0, 6283.185);
	const int playing = player_state() == PLAYER_PLAYING;

	ui_xform_push(0.0f, 0.0f, alpha);
	if (in_final) {
		const int d = sec_left < 1 ? 1 : (sec_left > 3 ? 3 : sec_left);
		const float beat = playing ? (float)(rem - (d - 1) * 1000) / 1000.0f : 0.0f;
		const float pop = 1.0f + (A.cfg.animations ? 0.20f * beat * beat : 0.0f);
		const float base_sc = 0.72f + 0.32f * kt;
		const float dscale = base_sc * pop;
		char num[4];
		snprintf(num, sizeof num, "%d", d);
		const float dw = ui_font_measure_scaled(UI_FONT_CODE, dscale, num);
		const float dh = ui_font_line_height(UI_FONT_CODE) * dscale;
		const float base_dw = ui_font_measure_scaled(UI_FONT_CODE, base_sc, "3") + 10.0f;
		const char *const lbl = "Приготовьтесь";
		float lw = 0.0f;
		ui_font_measure(UI_FONT_SM_B, lbl, &lw, NULL);
		const float dots_w = 56.0f;
		const float blk_w = dots_w + 18.0f + base_dw + 14.0f + lw;
		const float bx = body_x + (body_w - blk_w) * 0.5f * kt;

		// 3 amber countdown beats lighting down 3 -> 2 -> 1.
		for (int i = 0; i < 3; i++) {
			const int lit = i < d;
			const int active_dot = lit && (i == d - 1);
			const float r = (lit ? 6.2f : 4.6f) + (active_dot && A.cfg.animations ? 1.8f * beat : 0.0f);
			const float dx = bx + 8.0f + (float)i * 20.0f;
			if (active_dot)
				ui_glow(dx, cy, 18.0f, 18.0f, ui_with_alpha(accent, 0x3Eu), 1);
			ui_quad(dx - r, cy - r, r * 2.0f, r * 2.0f, r, 0.0f,
				lit ? ui_with_alpha(accent, active_dot ? 0xFFu : 0xB8u) : 0x30FFFFFFu);
		}

		// Large popping countdown digit 3, 2, 1.
		const float dcx = bx + dots_w + 18.0f + base_dw * 0.5f;
		ui_glow(dcx, cy, 34.0f + 10.0f * kt, 30.0f + 8.0f * kt,
			ui_with_alpha(accent, (uint32_t)(0x36 + 0x26 * beat)), 1);
		ui_font_draw_scaled(
			UI_FONT_CODE, dcx - dw * 0.5f, cy - dh * 0.5f - 1.0f, dscale, ui_with_alpha(accent, 0xFFu), num);

		ui_font_draw(UI_FONT_SM_B, bx + dots_w + 18.0f + base_dw + 14.0f,
			cy - ui_font_line_height(UI_FONT_SM_B) * 0.5f, 0xE6FFFFFFu, lbl);
	} else {
		const char *const lbl = b->prev_line < 0 ? "Вступление" : "Проигрыш";
		char tbuf[20];
		if (sec_left >= 60)
			snprintf(tbuf, sizeof tbuf, "%d:%02d", sec_left / 60, sec_left % 60);
		else
			snprintf(tbuf, sizeof tbuf, "%d с", sec_left);
		float lw = 0.0f;
		float tw = 0.0f;
		ui_font_measure(UI_FONT_SM_B, lbl, &lw, NULL);
		ui_font_measure(UI_FONT_SM_B, tbuf, &tw, NULL);
		const float dots_w = 52.0f;
		const float bar_w = fmaxf(dots_w + 14.0f + lw + 12.0f + tw + 18.0f, 196.0f + 76.0f * kt);
		const float bx = body_x + (body_w - bar_w) * 0.5f * kt;
		const float top_cy = cy - 9.0f;

		for (int i = 0; i < 3; i++) {
			const float wave = (playing && A.cfg.animations) ? (0.5f + 0.5f * sinf(t * 3.1f - (float)i * 0.9f)) : 0.4f;
			const float r = 4.2f + 1.4f * wave;
			const uint32_t da = (uint32_t)((0x48 + 0x90 * (0.30f + 0.45f * prog + 0.25f * wave)));
			const float dx = bx + 7.0f + (float)i * 18.0f;
			ui_quad(dx - r, top_cy - r, r * 2.0f, r * 2.0f, r, 0.0f, ui_with_alpha(accent, da > 0xFFu ? 0xFFu : da));
		}

		ui_font_draw(UI_FONT_SM_B, bx + dots_w + 10.0f, top_cy - ui_font_line_height(UI_FONT_SM_B) * 0.5f,
			0xD4FFFFFFu, lbl);
		const float pill_w = tw + 16.0f;
		const float pill_x = bx + bar_w - pill_w;
		ui_quad(pill_x, top_cy - 11.0f, pill_w, 22.0f, 11.0f, 0.0f, ui_with_alpha(accent, 0x26u));
		ui_rect_stroke(pill_x, top_cy - 11.0f, pill_w, 22.0f, 11.0f, 1.0f, ui_with_alpha(accent, 0x55u));
		text_centered_in(
			UI_FONT_SM_B, pill_x, pill_w, text_cy(UI_FONT_SM_B, top_cy - 11.0f, 22.0f) - 0.5f,
			ui_with_alpha(accent, 0xFFu), tbuf);

		// Slim progress track filling toward the moment vocals begin.
		const float ry = cy + 12.0f;
		ui_quad(bx, ry, bar_w, 3.5f, 1.75f, 0.0f, 0x22FFFFFFu);
		if (prog > 0.005f)
			ui_quad(bx, ry, bar_w * prog, 3.5f, 1.75f, 0.0f, ui_with_alpha(accent, 0xCCu));
	}
	ui_xform_pop();
}

static void draw_lyrics(uint32_t w, uint32_t h)
{
	const float vis = anim_ease_out(AN.lyrics_vis);
	if (vis <= 0.005f)
		return;
	const float fw = (float)w;
	const float kt = anim_ease_out(AN.lyrics_karaoke);
	const int has_bar = A.loaded || A.track_loading;
	const float panel_bottom = ui_panel_bottom(h);
	const float panel_x = (float)SIDEBAR_W + ((float)SHELL_PAD - (float)SIDEBAR_W) * kt;
	const float panel_y = (float)SHELL_PAD;
	const float panel_w = fw - panel_x - (float)SHELL_PAD;
	const float panel_h = panel_bottom - panel_y;

	// In karaoke mode, mask the sidebar and outer shell above the bottom player bar so text owns the whole stage.
	if (kt > 0.005f) {
		const uint32_t mask_rgb = A.cfg.winter ? 0x00050B16u : 0x00000000u;
		ui_quad(0.0f, 0.0f, fw, panel_bottom + 4.0f, 0.0f, 0.0f,
			ui_with_alpha(mask_rgb, (uint32_t)(255.0f * kt * vis)));
	}
	ui_xform_push(0.0f, (1.0f - vis) * 20.0f, vis);

	const float tint_mix = 0.78f + 0.14f * kt;
	const uint32_t bg_top = ((has_bar && A.cfg.adaptive_palette)
									 ? ui_lerp_argb(A.cfg.winter ? 0xFF0E1A2Eu : 0xFF14141A, A.bar_top, tint_mix)
									 : panel_bg_top()) | 0xFF000000u;
	const uint32_t bg_bot = ((has_bar && A.cfg.adaptive_palette)
									 ? ui_lerp_argb(A.cfg.winter ? 0xFF08101Eu : 0xFF0A0A0E, A.bar_bot, tint_mix)
									 : panel_bg_bot()) | 0xFF000000u;
	ui_grad_v(panel_x, panel_y, panel_w, panel_h, 16.0f, bg_top, bg_bot);
	if (kt > 0.01f && A.cfg.animations) {
		const float t = (float)fmod((double)frame_no / 60.0, 6283.185);
		const int playing = player_state() == PLAYER_PLAYING;
		const float amp = (playing ? 1.0f : 0.65f) * kt;
		const uint32_t glow_rgb = (has_bar && A.cfg.adaptive_palette)
			? (A.bar_top & 0x00FFFFFFu)
			: (A.cfg.winter ? 0x0038BDF8u : 0x006366F1u);
		ui_clip_push((int32_t)panel_x + 2, (int32_t)panel_y + 2, (int32_t)panel_w - 4, (int32_t)panel_h - 4);
		ui_glow(panel_x + panel_w * 0.28f + 60.0f * sinf(t * 0.42f),
			panel_y + panel_h * 0.34f + 35.0f * cosf(t * 0.33f), 420.0f, 300.0f,
			ui_with_alpha(glow_rgb, (uint32_t)(0x28 * amp)), 1);
		ui_glow(panel_x + panel_w * 0.74f + 50.0f * cosf(t * 0.37f),
			panel_y + panel_h * 0.66f + 30.0f * sinf(t * 0.46f), 400.0f, 280.0f,
			ui_with_alpha(A.cfg.winter ? 0x007DD3FCu : 0x00FED42Bu, (uint32_t)(0x12 * amp)), 1);
		ui_clip_pop();
	}
	if (A.cfg.winter)
		draw_winter_snow_layer(panel_x + 2.0f, panel_y + 2.0f, panel_w - 4.0f, panel_h - 4.0f,
			winter_flake_count(1), 0.26f, 0.78f, 0.65f, 320u, 0);
	ui_rect_stroke(panel_x, panel_y, panel_w, panel_h, 16.0f, 1.0f, A.cfg.winter ? 0x42BAE6FDu : 0x26FFFFFF);

	const JobKind ak = worker_active_kind();
	const int cur_att = job_is_lyrics(ak) ? W.progress.attempt : 0;
	const int max_att = job_is_lyrics(ak) ? W.progress.max_attempts : 0;

	// Header: compacts vertically in karaoke mode to maximize room for lyrics.
	const float hdr_h = 78.0f + (54.0f - 78.0f) * kt;
	const char *const badge = A.lyrics_mode == 1
		? "ПОИСК · LRCLIB"
		: (A.lyrics_karaoke
				  ? (A.lyrics_state == 2 && A.lyrics.synced ? "КАРАОКЕ · LRC" : "КАРАОКЕ")
				  : ((A.lyrics_state == 2 && A.lyrics.source[0])
							? (A.lyrics.synced ? "LRCLIB · LRC"
											   : (strcmp(A.lyrics.source, "Яндекс") == 0 ? "ЯНДЕКС" : "LRCLIB"))
							: "ТЕКСТЫ"));
	float btw = 0.0f;
	ui_font_measure(UI_FONT_XS, badge, &btw, NULL);
	const float pw = btw + 22.0f;
	const float px = panel_x + panel_w - 28.0f - pw;
	const float py = panel_y + (hdr_h - 24.0f) * 0.5f;
	ui_quad(px, py, pw, 24.0f, 12.0f, 0.0f, A.lyrics_karaoke ? 0x38FED42Bu : 0x22FED42Bu);
	ui_rect_stroke(px, py, pw, 24.0f, 12.0f, 1.0f, A.lyrics_karaoke ? 0x88FED42Bu : 0x55FED42Bu);
	text_centered_in(UI_FONT_XS, px, pw, text_cy(UI_FONT_XS, py, 24.0f) - 0.5f, UIM_AMBER, badge);

	float right_edge = px;
	if (A.lyrics_mode == 0) {
		char sz_badge[36];
		snprintf(sz_badge, sizeof sz_badge, "Aa · %s", lyrics_size_label(A.cfg.lyrics_size));
		float stw = 0.0f;
		ui_font_measure(UI_FONT_XS, sz_badge, &stw, NULL);
		const float spw = stw + 20.0f;
		const float spx = px - 10.0f - spw;
		ui_quad(spx, py, spw, 24.0f, 12.0f, 0.0f, 0x1AFFFFFFu);
		ui_rect_stroke(spx, py, spw, 24.0f, 12.0f, 1.0f, 0x2AFFFFFFu);
		text_centered_in(UI_FONT_XS, spx, spw, text_cy(UI_FONT_XS, py, 24.0f) - 0.5f, 0xD8FFFFFFu, sz_badge);
		right_edge = spx;
	}

	const float tx = panel_x + (36.0f - 8.0f * kt);
	const float tmax_w = fmaxf(80.0f, right_edge - tx - 18.0f);
	if (A.lyrics_mode == 1) {
		ui_font_draw(UI_FONT_LG, tx, panel_y + 18.0f * (1.0f - kt * 0.45f), UIM_TEXT, "Выбор текста вручную");
		if (kt < 0.6f) {
			char qsub[300];
			if (A.lyrics_query[0])
				snprintf(qsub, sizeof qsub, "Запрос: «%s»", A.lyrics_query);
			else
				snprintf(qsub, sizeof qsub, "Нажмите X, чтобы ввести запрос");
			ui_font_draw_ellipsis(UI_FONT_SM, tx, panel_y + 46.0f, tmax_w, UIM_TEXT_SUB, qsub);
		}
	} else if (A.lyrics_karaoke && (A.loaded || A.track_loading)) {
		const YmTrack *const tr = A.track_loading ? &A.pending_track : &A.current;
		const XsdkTexture *const ctex = tr->cover_uri[0] ? cover_find(tr->cover_uri) : NULL;
		float lx = tx;
		float lw_max = tmax_w;
		if (ctex) {
			draw_cover_art(tx, panel_y + (hdr_h - 30.0f) * 0.5f, 30.0f, 6.0f, ctex, 0x28FFFFFFu);
			lx += 40.0f;
			lw_max = fmaxf(60.0f, lw_max - 40.0f);
		}
		char line[416];
		if (tr->artist[0])
			snprintf(line, sizeof line, "%s  ·  %s", tr->title, tr->artist);
		else
			snprintf(line, sizeof line, "%s", tr->title);
		ui_font_draw_ellipsis(UI_FONT_MD, lx, text_cy(UI_FONT_MD, panel_y, hdr_h) - 0.5f, lw_max, 0xCCFFFFFFu, line);
	} else if (A.track_loading) {
		draw_track_title(UI_FONT_LG, tx, panel_y + 18.0f, tmax_w, UIM_TEXT, A.pending_track.title,
			A.pending_track.explicit_content);
		ui_font_draw_ellipsis(UI_FONT_SM, tx, panel_y + 46.0f, tmax_w, UIM_TEXT_SUB,
			A.pending_track.artist[0] ? A.pending_track.artist : "Загрузка трека…");
	} else if (A.loaded) {
		draw_track_title(UI_FONT_LG, tx, panel_y + 18.0f, tmax_w, UIM_TEXT, A.current.title,
			A.current.explicit_content);
		ui_font_draw_ellipsis(UI_FONT_SM, tx, panel_y + 46.0f, tmax_w, UIM_TEXT_SUB,
			A.current.artist[0] ? A.current.artist : "—");
	} else {
		ui_font_draw(UI_FONT_LG, tx, text_cy(UI_FONT_LG, panel_y, hdr_h), UIM_TEXT, "Текст песни");
	}
	if (kt < 0.95f)
		ui_quad(panel_x + 30.0f, panel_y + hdr_h, panel_w - 60.0f, 1.0f, 0.0f, 0.0f,
			ui_with_alpha(0x00FFFFFFu, (uint32_t)(0x1F * (1.0f - kt))));

	const float side_pad = 48.0f + (70.0f - 48.0f) * kt;
	const float body_x = panel_x + side_pad;
	const float body_y = panel_y + hdr_h + (A.lyrics_karaoke ? 2.0f : 10.0f);
	const float body_w = panel_w - side_pad * 2.0f;
	const float body_h = panel_bottom - body_y - (A.lyrics_karaoke ? 36.0f : 44.0f);
	const int manual_scroll = A.now < A.lyrics_manual_until;

	ui_clip_push((int32_t)panel_x + 12, (int32_t)body_y, (int32_t)panel_w - 24, (int32_t)body_h);
	if (A.lyrics_mode == 1) {
		if (A.lyrics_search_state == 1) {
			char msg[96];
			if (cur_att > 0 && max_att > 1)
				snprintf(msg, sizeof msg, "Ищем варианты на LRCLIB (попытка %d/%d)%s", cur_att, max_att,
					animated_dots());
			else
				snprintf(msg, sizeof msg, "Ищем варианты на LRCLIB%s", animated_dots());
			text_centered_in(UI_FONT_MD, body_x, body_w, body_y + body_h * 0.44f, UIM_TEXT_SUB, msg);
		} else if (A.lyrics_search_state == 3) {
			text_centered_in(UI_FONT_LG, body_x, body_w, body_y + body_h * 0.36f, UIM_TEXT,
				A.lyrics_search_err[0] ? A.lyrics_search_err : "Ошибка поиска на LRCLIB (3 попытки)");
			text_centered_in(UI_FONT_SM, body_x, body_w, body_y + body_h * 0.36f + 38.0f, UIM_TEXT_DIM,
				"Нажмите A для повтора или X, чтобы изменить запрос");
		} else if (A.lyrics_hits.count == 0) {
			text_centered_in(UI_FONT_LG, body_x, body_w, body_y + body_h * 0.36f, UIM_TEXT, "Ничего не найдено");
			text_centered_in(UI_FONT_SM, body_x, body_w, body_y + body_h * 0.36f + 38.0f, UIM_TEXT_DIM,
				"Попробуйте сократить запрос (только название или исполнитель) · X или A");
		} else {
			if (A.lyrics_hit_sel < 0)
				A.lyrics_hit_sel = 0;
			if (A.lyrics_hit_sel >= A.lyrics_hits.count)
				A.lyrics_hit_sel = A.lyrics_hits.count - 1;
			const float row_h = 54.0f;
			const float pitch = 60.0f;
			int vis_h = (int)((body_h - 8.0f) / pitch);
			if (vis_h < 1)
				vis_h = 1;
			if (vis_h > A.lyrics_hits.count)
				vis_h = A.lyrics_hits.count;
			anim_list_step(&AN.lyr_hits_list, 0x71000000u ^ anim_str_hash(A.lyrics_query), A.lyrics_hits.count,
				A.lyrics_hit_sel, 1, vis_h, pitch);
			const float rx = panel_x + 30.0f;
			const float rw = panel_w - 60.0f;
			if (AN.lyr_hits_list.sel_a > 0.01f) {
				const float sy = body_y + 8.0f + AN.lyr_hits_list.sel_pos - AN.lyr_hits_list.scroll_y;
				ui_quad(rx, sy, rw, row_h, 12.0f, 0.0f, 0x26FED42Bu);
				ui_rect_stroke(rx, sy, rw, row_h, 12.0f, 1.5f, 0xCCFED42Bu);
			}
			int h0 = (int)(AN.lyr_hits_list.scroll_y / pitch) - 1;
			int h1 = h0 + vis_h + 2;
			if (h0 < 0)
				h0 = 0;
			if (h1 >= A.lyrics_hits.count)
				h1 = A.lyrics_hits.count - 1;
			for (int idx = h0; idx <= h1; idx++) {
				const YmLyricHit *const hit = &A.lyrics_hits.items[idx];
				const int sel = idx == A.lyrics_hit_sel;
				const float ry = body_y + 8.0f + (float)idx * pitch - AN.lyr_hits_list.scroll_y;
				if (!sel)
					ui_quad(rx, ry, rw, row_h, 12.0f, 0.0f, 0x10FFFFFFu);

				char num[12];
				snprintf(num, sizeof num, "%d", idx + 1);
				text_centered_in(UI_FONT_SM, rx + 8.0f, 30.0f, text_cy(UI_FONT_SM, ry, row_h) - 0.5f,
					sel ? UIM_AMBER : UIM_TEXT_DIM, num);

				// Right side: duration + LRC/TXT/ИНСТР pill.
				char dstr[16] = "—";
				if (hit->duration_s > 0)
					format_ms(hit->duration_s * 1000, dstr, sizeof dstr);
				const float dur_rx = rx + rw - 16.0f;
				text_right_at(UI_FONT_XS, dur_rx, text_cy(UI_FONT_XS, ry, row_h) - 0.5f, UIM_TEXT_SUB, dstr);

				const char *const tag = hit->instrumental ? "ИНСТР" : (hit->has_synced ? "LRC" : "TXT");
				float tw_t = 0.0f;
				ui_font_measure(UI_FONT_XS, tag, &tw_t, NULL);
				const float tag_w = tw_t + 16.0f;
				const float tag_x = dur_rx - 48.0f - tag_w;
				const float tag_y = ry + (row_h - 22.0f) * 0.5f;
				ui_quad(tag_x, tag_y, tag_w, 22.0f, 11.0f, 0.0f, hit->has_synced ? 0x34FED42B : 0x1EFFFFFF);
				text_centered_in(UI_FONT_XS, tag_x, tag_w, text_cy(UI_FONT_XS, tag_y, 22.0f) - 0.5f,
					hit->has_synced ? UIM_AMBER : UIM_TEXT_SUB, tag);

				const float info_x = rx + 46.0f;
				const float info_w = tag_x - info_x - 16.0f;
				ui_font_draw_ellipsis(UI_FONT_MD, info_x, ry + 8.0f, info_w, sel ? 0xFFFFFFFFu : UIM_TEXT,
					hit->title[0] ? hit->title : "Без названия");
				char sub[280];
				if (hit->artist[0] && hit->album[0])
					snprintf(sub, sizeof sub, "%s · %s", hit->artist, hit->album);
				else if (hit->artist[0])
					snprintf(sub, sizeof sub, "%s", hit->artist);
				else if (hit->album[0])
					snprintf(sub, sizeof sub, "%s", hit->album);
				else
					snprintf(sub, sizeof sub, "LRCLIB #%d", hit->id);
				ui_font_draw_ellipsis(UI_FONT_SM, info_x, ry + 30.0f, info_w, UIM_TEXT_DIM, sub);
			}
		}
	} else if (!A.loaded && !A.track_loading) {
		A.lyrics_max_scroll = 0.0f;
		text_centered_in(UI_FONT_MD, body_x, body_w, body_y + body_h * 0.44f, UIM_TEXT_SUB,
			"Включите трек, чтобы посмотреть текст");
	} else if (A.track_loading || A.lyrics_state == 0 || A.lyrics_state == 1) {
		A.lyrics_max_scroll = 0.0f;
		char msg[96];
		if (A.track_loading) {
			snprintf(msg, sizeof msg, "Загружаем трек%s", animated_dots());
		} else {
			const char *const verb = ak == JOB_LYRICS_PICK ? "Загружаем выбранный текст" : "Ищем текст песни";
			if (cur_att > 0 && max_att > 1)
				snprintf(msg, sizeof msg, "%s (попытка %d/%d)%s", verb, cur_att, max_att, animated_dots());
			else
				snprintf(msg, sizeof msg, "%s%s", verb, animated_dots());
		}
		text_centered_in(UI_FONT_MD, body_x, body_w, body_y + body_h * 0.44f, UIM_TEXT_SUB, msg);
	} else if (A.lyrics_state == 3 || A.lyrics_state == 4) {
		A.lyrics_max_scroll = 0.0f;
		const float cy0 = body_y + body_h * 0.34f;
		const char *const headline = A.lyrics_state == 3
			? "Текст для этого трека не найден"
			: (A.lyrics_err[0] ? A.lyrics_err : "Не удалось загрузить текст (3 попытки)");
		text_centered_in(UI_FONT_LG, body_x, body_w, cy0, UIM_TEXT, headline);
		text_centered_in(UI_FONT_SM, body_x, body_w, cy0 + 36.0f, UIM_TEXT_DIM,
			"Проверены LRCLIB (до 3 попыток) и Яндекс Музыка · можно выбрать вариант вручную");

		const float p1_w = 166.0f;
		const float p2_w = 134.0f;
		const float gap = 14.0f;
		const float sx = body_x + (body_w - (p1_w + gap + p2_w)) * 0.5f;
		const float sy = cy0 + 76.0f;
		ui_quad(sx, sy, p1_w, 36.0f, 18.0f, 0.0f, UIM_AMBER);
		draw_inline_cap(sx + 10.0f, sy + 18.0f, "A", 1);
		ui_font_draw(UI_FONT_SM_B, sx + 38.0f, text_cy(UI_FONT_SM_B, sy, 36.0f) - 0.5f, UIM_TEXT_DARK,
			"Найти вручную");

		const float sx2 = sx + p1_w + gap;
		ui_quad(sx2, sy, p2_w, 36.0f, 18.0f, 0.0f, UIM_GLASS);
		ui_rect_stroke(sx2, sy, p2_w, 36.0f, 18.0f, 1.0f, 0x2CFFFFFF);
		draw_inline_cap(sx2 + 10.0f, sy + 18.0f, "X", 0);
		ui_font_draw(UI_FONT_SM_B, sx2 + 38.0f, text_cy(UI_FONT_SM_B, sy, 36.0f) - 0.5f, UIM_TEXT, "Повторить");
	} else if (A.lyrics.instrumental) {
		A.lyrics_max_scroll = 0.0f;
		ui_icon(UI_ICON_NOTE, panel_x + panel_w * 0.5f - 20.0f, body_y + body_h * 0.34f, 40.0f, UIM_AMBER);
		text_centered_in(UI_FONT_LG, body_x, body_w, body_y + body_h * 0.34f + 54.0f, UIM_TEXT,
			"Инструментальная композиция");
	} else {
		UiFontId lfont = UI_FONT_LG;
		float lscale = 1.0f;
		lyrics_font_spec(A.lyrics_karaoke, &lfont, &lscale);
		const float tgt_w = A.lyrics_karaoke ? (fw - (float)SHELL_PAD * 2.0f - 140.0f)
											 : (fw - (float)SIDEBAR_W - (float)SHELL_PAD - 96.0f);
		if (LYR_WRAP.gen != A.lyrics_gen || fabsf(LYR_WRAP.width - tgt_w) > 1.0f || LYR_WRAP.font != lfont ||
			fabsf(LYR_WRAP.scale - lscale) > 0.005f || LYR_WRAP.karaoke != A.lyrics_karaoke)
			lyrics_rebuild_wrap(tgt_w, lfont, lscale, A.lyrics_karaoke);

		A.lyrics_max_scroll = fmaxf(0.0f, LYR_WRAP.content_h - body_h);

		int active_line = -1;
		const LyricBreak *active_break = NULL;
		const int32_t pos = (int32_t)player_position_ms() + 180;
		if (A.lyrics.synced && A.lyrics.line_count > 0) {
			for (int i = 0; i < A.lyrics.line_count; i++) {
				if (A.lyrics.lines[i].time_ms <= pos)
					active_line = i;
				else
					break;
			}
			for (int i = 0; i < LYR_WRAP.break_count; i++) {
				if (pos >= LYR_WRAP.breaks[i].start_ms && pos < LYR_WRAP.breaks[i].end_ms) {
					active_break = &LYR_WRAP.breaks[i];
					break;
				}
			}
			if (!manual_scroll) {
				int have_target = 0;
				float target = 0.0f;
				if (active_break) {
					have_target = 1;
					if (active_break->prev_line < 0)
						target = 0.0f;
					else
						target = (active_break->y + active_break->h * 0.5f) - body_h * 0.36f;
				} else if (active_line >= 0) {
					float first_y = -1.0f;
					float last_b = 0.0f;
					for (int i = 0; i < LYR_WRAP.count; i++) {
						if (LYR_WRAP.rows[i].line_idx == active_line) {
							if (first_y < 0.0f)
								first_y = LYR_WRAP.rows[i].y;
							last_b = LYR_WRAP.rows[i].y + LYR_WRAP.rows[i].h;
						} else if (LYR_WRAP.rows[i].line_idx > active_line) {
							break;
						}
					}
					if (first_y >= 0.0f) {
						have_target = 1;
						target = (first_y + last_b) * 0.5f - body_h * (0.42f + 0.03f * kt);
					}
				}
				if (have_target) {
					if (target < 0.0f)
						target = 0.0f;
					if (target > A.lyrics_max_scroll)
						target = A.lyrics_max_scroll;
					if (!A.lyrics_scroll_init) {
						A.lyrics_scroll_y = target;
						A.lyrics_scroll_init = 1;
					} else {
						A.lyrics_scroll_y = anim_damp(A.lyrics_scroll_y, target, 10.0f, 0.25f);
					}
				}
			}
		}
		if (A.lyrics_scroll_y < 0.0f)
			A.lyrics_scroll_y = 0.0f;
		if (A.lyrics_scroll_y > A.lyrics_max_scroll)
			A.lyrics_scroll_y = A.lyrics_max_scroll;

		// Soft horizontal glow behind the active synced line block in karaoke mode.
		if (A.lyrics.synced && !active_break && active_line >= 0 && kt > 0.05f) {
			float fy = -1.0f;
			float lb = 0.0f;
			float mw = 0.0f;
			for (int i = 0; i < LYR_WRAP.count; i++) {
				if (LYR_WRAP.rows[i].line_idx == active_line) {
					if (fy < 0.0f)
						fy = LYR_WRAP.rows[i].y;
					lb = LYR_WRAP.rows[i].y + LYR_WRAP.rows[i].h;
					if (LYR_WRAP.rows[i].w > mw)
						mw = LYR_WRAP.rows[i].w;
				} else if (LYR_WRAP.rows[i].line_idx > active_line) {
					break;
				}
			}
			if (fy >= 0.0f) {
				const float mid_y = body_y + (fy + lb) * 0.5f - A.lyrics_scroll_y;
				if (mid_y + (lb - fy) >= body_y && mid_y - (lb - fy) <= body_y + body_h) {
					const float gcx = body_x + body_w * 0.5f;
					ui_glow(gcx, mid_y, fmaxf(180.0f, mw * 0.62f), fmaxf(32.0f, (lb - fy) * 0.85f),
						ui_with_alpha(A.cfg.winter ? 0x007DD3FCu : 0x00FED42Bu, (uint32_t)(0x1C * kt)), 1);
				}
			}
		}

		// Instrumental intro / interlude countdown directly above the upcoming vocal line.
		if (A.lyrics.synced && active_break) {
			const float bcy = body_y + active_break->y + active_break->h * 0.5f - A.lyrics_scroll_y;
			if (bcy + 48.0f >= body_y && bcy - 48.0f <= body_y + body_h)
				draw_lyrics_countdown(active_break, pos, body_x, body_w, bcy, kt);
		}

		const uint32_t past_col = ui_lerp_argb(0x4EFFFFFFu, 0x38FFFFFFu, kt);
		const uint32_t next_col = ui_lerp_argb(0x7AFFFFFFu, 0x6CFFFFFFu, kt);
		char tmp[256];
		for (int i = 0; i < LYR_WRAP.count; i++) {
			const LyricWrapRow *const r = &LYR_WRAP.rows[i];
			const float sy = body_y + r->y - A.lyrics_scroll_y;
			if (sy + r->h < body_y - 4.0f)
				continue;
			if (sy > body_y + body_h + 4.0f)
				break;
			size_t n = r->len;
			if (n >= sizeof tmp)
				n = sizeof tmp - 1u;
			memcpy(tmp, A.lyrics.pool + r->off, n);
			tmp[n] = '\0';

			const int is_active = A.lyrics.synced && !active_break && (r->line_idx == active_line);
			uint32_t col = 0xE2FFFFFFu;
			if (A.lyrics.synced) {
				if (is_active)
					col = 0xFFFFFFFFu;
				else if (active_break && r->line_idx == active_break->next_line)
					col = 0xB8FFFFFFu;
				else if ((active_break && r->line_idx <= active_break->prev_line) ||
					(active_line >= 0 && r->line_idx < active_line))
					col = past_col;
				else
					col = next_col;
			}
			const float rx = body_x + (body_w - r->w) * 0.5f * kt;
			if (is_active && kt < 0.95f)
				ui_quad(body_x - 16.0f, sy + 5.0f, 4.0f, fmaxf(8.0f, r->h - 10.0f), 2.0f, 0.0f,
					ui_with_alpha(UIM_AMBER, (uint32_t)(0xFF * (1.0f - kt))));
			ui_font_draw_scaled(LYR_WRAP.font, rx, sy, LYR_WRAP.scale, col, tmp);
		}

		// Seamless top/bottom fade edges matching the vertical panel tint.
		const float fade_top_h = 34.0f + 16.0f * kt;
		const float fade_bot_h = 38.0f + 18.0f * kt;
		const uint32_t fade_top = ui_lerp_argb(bg_top, bg_bot, (body_y - panel_y) / panel_h);
		const uint32_t fade_bot = ui_lerp_argb(bg_top, bg_bot, (body_y + body_h - panel_y) / panel_h);
		ui_grad_v(panel_x + 12.0f, body_y, panel_w - 24.0f, fade_top_h, 0.0f, fade_top, fade_top & 0x00FFFFFFu);
		ui_grad_v(panel_x + 12.0f, body_y + body_h - fade_bot_h, panel_w - 24.0f, fade_bot_h, 0.0f,
			fade_bot & 0x00FFFFFFu, fade_bot);
	}
	ui_clip_pop();

	HintPair hints[7];
	int nh = 0;
	if (A.lyrics_mode == 1) {
		hints[nh++] = (HintPair){ "A",
			A.lyrics_search_state == 3 ? "Повторить" : (A.lyrics_hits.count > 0 ? "Выбрать" : "Искать") };
		hints[nh++] = (HintPair){ "X", "Новый запрос" };
		hints[nh++] = (HintPair){ "LS / ↑↓", "Список" };
		hints[nh++] = (HintPair){ "B", "Назад" };
		hints[nh++] = (HintPair){ "LT", "Закрыть" };
	} else if (A.lyrics_karaoke) {
		hints[nh++] = (HintPair){ "B", "Обычный" };
		hints[nh++] = (HintPair){ "LT", "Закрыть" };
		hints[nh++] = (HintPair){ "LS", "Размер" };
		hints[nh++] = (HintPair){ "↑↓", "Скролл" };
		static char lyr_seek[16];
		snprintf(lyr_seek, sizeof lyr_seek, "±%dс", A.cfg.seek_step_s);
		hints[nh++] = (HintPair){ "RS←→", lyr_seek };
		if (A.lyrics_state == 2 && A.lyrics.synced && manual_scroll)
			hints[nh++] = (HintPair){ "A", "К текущей" };
		else if (A.lyrics_state == 3 || A.lyrics_state == 4)
			hints[nh++] = (HintPair){ "A", "Найти вручную" };
		else
			hints[nh++] = (HintPair){ "RT", "Другой текст" };
	} else {
		hints[nh++] = (HintPair){ "LT / B", "Закрыть" };
		hints[nh++] = (HintPair){ "BACK", "Караоке" };
		hints[nh++] = (HintPair){ "LS", "Размер" };
		hints[nh++] = (HintPair){ "↑↓", "Скролл" };
		if (A.lyrics_state == 2 && A.lyrics.synced && manual_scroll)
			hints[nh++] = (HintPair){ "A", "К текущей" };
		else if (A.lyrics_state == 3 || A.lyrics_state == 4)
			hints[nh++] = (HintPair){ "A", "Найти вручную" };
		else
			hints[nh++] = (HintPair){ "RT", "Другой текст" };
		hints[nh++] = (HintPair){ "X", "Обновить" };
	}
	if (A.lyrics_karaoke && A.lyrics_mode == 0)
		ui_xform_push(0.0f, 0.0f, 0.72f);
	draw_hint_row(panel_x, panel_w, panel_bottom - (A.lyrics_karaoke ? 18.0f : 22.0f), hints, nh);
	if (A.lyrics_karaoke && A.lyrics_mode == 0)
		ui_xform_pop();
	draw_winter_panel_trim(panel_x, panel_y, panel_w, 16.0f, 1, 1, 505u);
	ui_xform_pop();
	if (A.lyrics_open)
		draw_toast(panel_x, panel_y, panel_w);
}

/* --------------------------------------------------------------- input */

static void toggle_play_pause(void)
{
	AN.play_pulse = A.cfg.animations ? 1.0f : 0.0f;
	const PlayerState ps = player_state();
	if (ps == PLAYER_PLAYING) {
		player_pause();
	} else if (ps == PLAYER_PAUSED) {
		player_resume();
	} else if (ps == PLAYER_ENDED) {
		report_track_end(1);
		A.end_handled = 0;
		A.auto_skip_count = 0;
		if (A.repeat_mode == 1) {
			player_seek_ms(0);
			A.play_started_at = A.now;
			begin_track_telemetry(&A.current, 0);
		} else if (queue_next_index() >= 0 || A.wave_mode) {
			advance_playback(0);
		} else if (A.loaded) {
			player_seek_ms(0);
			A.play_started_at = A.now;
			begin_track_telemetry(&A.current, 0);
		}
	}
}

// Returns 1 and copies the target track when pressing Y in the current screen/focus targets a track (not an artist).
static int track_y_target(YmTrack *out)
{
	if (!A.have_token || A.screen == SCR_AUTH || A.artist_pick_open || A.nav_focus)
		return 0;
	if (A.lyrics_open) {
		if (A.lyrics_mode == 0 && A.loaded && A.current.id[0]) {
			*out = A.current;
			return 1;
		}
		return 0;
	}
	if (A.screen == SCR_SETTINGS || A.screen == SCR_PLAYLISTS)
		return 0;
	if (A.screen == SCR_HOME) {
		if ((A.home_sel == 4 && home_playlist_list(NULL) != NULL) ||
			(A.home_sel == 5 && A.liked_artists.count > 0))
			return 0;
		if (A.loaded && A.current.id[0]) {
			*out = A.current;
			return 1;
		}
		return 0;
	}
	if (A.screen == SCR_ARTIST) {
		if (A.artist_focus == 1 && A.artist.tracks.count > 0 && A.artist_trk_sel < A.artist.tracks.count) {
			*out = A.artist.tracks.items[A.artist_trk_sel];
			return 1;
		}
		return 0;
	}
	if (A.screen == SCR_ALBUM) {
		if (A.album_tracks.count > 0 && A.album_sel < A.album_tracks.count) {
			*out = A.album_tracks.items[A.album_sel];
			return 1;
		}
		if (A.loaded && A.current.id[0]) {
			*out = A.current;
			return 1;
		}
		return 0;
	}
	if (A.screen == SCR_PLAYLIST) {
		if (A.playlist_tracks.count > 0 && A.playlist_sel < A.playlist_tracks.count) {
			*out = A.playlist_tracks.items[A.playlist_sel];
			return 1;
		}
		if (A.loaded && A.current.id[0]) {
			*out = A.current;
			return 1;
		}
		return 0;
	}
	if (A.screen == SCR_SEARCH && (A.search_tab == 1 || A.search_tab_focus))
		return 0;
	if (A.list.count > 0 && A.sel < A.list.count) {
		*out = A.list.items[A.sel];
		return 1;
	}
	if (A.loaded && A.current.id[0]) {
		*out = A.current;
		return 1;
	}
	return 0;
}

static void handle_input(uint16_t pressed, uint16_t ls_nav)
{
	if (kb_is_open())
		return;

	if (A.screen == SCR_AUTH) {
		if (pressed & INPUT_GAMEPAD_A) {
			A.have_code = 0;
			A.status[0] = '\0';
			A.status_is_error = 0;
			start_auth_code();
		}
		return;
	}

	// Quick section cycle with RB from any logged-in screen (strictly matches sidebar NAV_ORDER).
	if ((pressed & INPUT_GAMEPAD_RIGHT_SHOULDER) && !A.lyrics_open) {
		const Screen base = (A.screen == SCR_ARTIST || A.screen == SCR_ALBUM || A.screen == SCR_PLAYLIST)
			? (A.hist_len > 0 ? A.hist[0].screen : SCR_HOME)
			: A.screen;
		int cur = 0;
		for (int i = 0; i < NAV_COUNT; i++)
			if (NAV_ORDER[i] == base)
				cur = i;
		open_screen(NAV_ORDER[(cur + 1) % NAV_COUNT]);
		return;
	}

	if (pressed & INPUT_GAMEPAD_LEFT_SHOULDER) {
		A.repeat_mode = (A.repeat_mode + 1) % 3;
		settings_save();
		static const char *const repeat_names[] = { "Повтор выкл.", "Повтор трека", "Повтор списка" };
		set_status("%s", repeat_names[A.repeat_mode]);
	}

	if (pressed & (INPUT_GAMEPAD_START | INPUT_GAMEPAD_RIGHT_THUMB))
		toggle_play_pause();

	if (A.artist_pick_open) {
		const uint16_t nav = (uint16_t)(pressed | ls_nav);
		if (pressed & INPUT_GAMEPAD_B) {
			A.artist_pick_open = 0;
			return;
		}
		if ((nav & INPUT_GAMEPAD_DPAD_UP) && A.artist_pick_sel > 0)
			A.artist_pick_sel--;
		if ((nav & INPUT_GAMEPAD_DPAD_DOWN) && A.artist_pick_sel + 1 < A.artist_pick_count)
			A.artist_pick_sel++;
		if ((pressed & INPUT_GAMEPAD_A) && A.artist_pick_sel < A.artist_pick_count) {
			const YmArtistRef pick = A.artist_pick_items[A.artist_pick_sel];
			open_artist_page(pick.id, pick.name, 1);
		}
		return;
	}

	if (A.lyrics_open) {
		const uint16_t nav = (uint16_t)(pressed | ls_nav);
		if (A.lyrics_mode == 1) {
			if (pressed & INPUT_GAMEPAD_B) {
				A.lyrics_mode = 0;
				if (A.lyrics_manual_req == 1)
					A.lyrics_manual_req = 0;
				if (worker_active_kind() == JOB_LYRICS_SEARCH) {
					A.lyrics_req_seq++;
					worker_cancel_background();
				}
				return;
			}
			if (pressed & INPUT_GAMEPAD_X) {
				lyrics_open_search_kb();
				return;
			}
			if ((nav & INPUT_GAMEPAD_DPAD_UP) && A.lyrics_hit_sel > 0)
				A.lyrics_hit_sel--;
			if ((nav & INPUT_GAMEPAD_DPAD_DOWN) && A.lyrics_hit_sel + 1 < A.lyrics_hits.count)
				A.lyrics_hit_sel++;
			if (pressed & INPUT_GAMEPAD_A) {
				if (A.lyrics_search_state == 2 && A.lyrics_hits.count > 0 &&
					A.lyrics_hit_sel < A.lyrics_hits.count) {
					lyrics_request_pick(A.lyrics_hits.items[A.lyrics_hit_sel].id);
				} else if (A.lyrics_search_state == 3 && A.lyrics_query[0]) {
					lyrics_request_search(A.lyrics_query);
				} else if (A.lyrics_search_state != 1) {
					lyrics_open_search_kb();
				}
			}
			return;
		}
		if (pressed & INPUT_GAMEPAD_BACK) {
			A.lyrics_karaoke = !A.lyrics_karaoke;
			A.lyrics_scroll_init = 0;
			set_status(A.lyrics_karaoke ? "Режим караоке" : "Обычный вид текста");
			return;
		}
		if (pressed & INPUT_GAMEPAD_LEFT_THUMB) {
			A.cfg.lyrics_size = (A.cfg.lyrics_size + 1) % 4;
			A.lyrics_scroll_init = 0;
			settings_save();
			set_status("Размер текста: %s", lyrics_size_label(A.cfg.lyrics_size));
			return;
		}
		if (pressed & INPUT_GAMEPAD_B) {
			if (A.lyrics_karaoke) {
				A.lyrics_karaoke = 0;
				A.lyrics_scroll_init = 0;
				return;
			}
			lyrics_close();
			return;
		}
		if (pressed & INPUT_GAMEPAD_A) {
			if ((A.lyrics_state == 3 || A.lyrics_state == 4) && A.loaded && !A.track_loading)
				lyrics_open_search_kb();
			else
				A.lyrics_manual_until = 0.0;
		}
		if ((pressed & INPUT_GAMEPAD_X) && A.loaded && !A.track_loading && A.lyrics_state != 1) {
			A.lyrics_manual_req = 0;
			A.lyrics_state = 0;
			A.lyrics_err[0] = '\0';
			A.lyrics_scroll_init = 0;
			A.lyrics_manual_until = 0.0;
		}
		if ((pressed & INPUT_GAMEPAD_Y) && A.loaded)
			start_favorite(&A.current, !A.current.liked);
		const float lyr_step = fmaxf(84.0f, (LYR_WRAP.count > 0 ? LYR_WRAP.rows[0].h : 31.0f) * 3.0f);
		if (nav & INPUT_GAMEPAD_DPAD_UP) {
			A.lyrics_scroll_y = fmaxf(0.0f, A.lyrics_scroll_y - lyr_step);
			A.lyrics_scroll_init = 1;
			A.lyrics_manual_until = A.now + 5.0;
		}
		if (nav & INPUT_GAMEPAD_DPAD_DOWN) {
			A.lyrics_scroll_y = fminf(A.lyrics_max_scroll, A.lyrics_scroll_y + lyr_step);
			A.lyrics_scroll_init = 1;
			A.lyrics_manual_until = A.now + 5.0;
		}
		if (pressed & INPUT_GAMEPAD_DPAD_LEFT)
			seek_by(-1);
		if (pressed & INPUT_GAMEPAD_DPAD_RIGHT)
			seek_by(1);
		return;
	}

	const uint16_t nav = (uint16_t)(pressed | ls_nav);
	// Universal sidebar navigation: reachable with Left from the leftmost item on every screen.
	if (A.nav_focus) {
		if ((nav & INPUT_GAMEPAD_DPAD_UP) && A.nav_sel > 0)
			A.nav_sel--;
		if ((nav & INPUT_GAMEPAD_DPAD_DOWN) && A.nav_sel + 1 < NAV_COUNT)
			A.nav_sel++;
		if ((nav & INPUT_GAMEPAD_DPAD_RIGHT) || (pressed & INPUT_GAMEPAD_B))
			A.nav_focus = 0;
		if (pressed & INPUT_GAMEPAD_A) {
			A.nav_focus = 0;
			open_screen(NAV_ORDER[A.nav_sel]);
		}
		return;
	}

	if (A.screen == SCR_SETTINGS) {
		if (nav & INPUT_GAMEPAD_DPAD_LEFT) {
			enter_sidebar();
			return;
		}
		if ((nav & INPUT_GAMEPAD_DPAD_UP) && A.settings_sel > 0)
			A.settings_sel--;
		if ((nav & INPUT_GAMEPAD_DPAD_DOWN) && A.settings_sel + 1 < SETTINGS_ROW_COUNT)
			A.settings_sel++;
		if (nav & INPUT_GAMEPAD_DPAD_RIGHT)
			settings_adjust_row(A.settings_sel, 1, 0);
		if (pressed & INPUT_GAMEPAD_A)
			settings_adjust_row(A.settings_sel, 1, 1);
		if (pressed & INPUT_GAMEPAD_X) {
			const int keep_chosen = A.cfg.theme_chosen;
			settings_defaults();
			A.cfg.theme_chosen = keep_chosen;
			settings_save();
			set_status("Настройки сброшены");
		}
		if (pressed & INPUT_GAMEPAD_B) {
			A.nav_focus = 0;
			A.screen = SCR_HOME;
		}
		return;
	}

	if (A.screen == SCR_HOME) {
		clamp_home_pl_sel();
		clamp_home_artist_sel();
		int home_pl_tab = 0;
		const YmPlaylistList *const home_pl = home_playlist_list(&home_pl_tab);
		const int has_pl = home_pl != NULL && home_pl->count > 0;
		const int has_artists = A.liked_artists.count > 0;
		if (nav & INPUT_GAMEPAD_DPAD_UP) {
			if (A.home_sel == 5) {
				const int col = A.home_artist_sel - A.home_artist_off;
				const int c = col < 0 ? 0 : (col > 2 ? 2 : col);
				if (has_pl) {
					const int tgt = A.home_pl_off + c;
					A.home_pl_sel = tgt < home_pl->count ? tgt : home_pl->count - 1;
					clamp_home_pl_sel();
					A.home_sel = 4;
				} else {
					A.home_sel = 1 + c;
				}
			} else if (A.home_sel == 4) {
				const int col = A.home_pl_sel - A.home_pl_off;
				A.home_sel = 1 + (col < 0 ? 0 : (col > 2 ? 2 : col));
			} else if (A.home_sel > 0) {
				A.home_sel = 0;
			}
		}
		if (nav & INPUT_GAMEPAD_DPAD_DOWN) {
			if (A.home_sel == 0) {
				A.home_sel = 1;
			} else if (A.home_sel >= 1 && A.home_sel <= 3) {
				const int c = A.home_sel - 1;
				if (has_pl) {
					const int tgt = A.home_pl_off + c;
					A.home_pl_sel = tgt < home_pl->count ? tgt : home_pl->count - 1;
					clamp_home_pl_sel();
					A.home_sel = 4;
				} else if (has_artists) {
					const int tgt = A.home_artist_off + c;
					A.home_artist_sel = tgt < A.liked_artists.count ? tgt : A.liked_artists.count - 1;
					clamp_home_artist_sel();
					A.home_sel = 5;
				}
			} else if (A.home_sel == 4 && has_artists) {
				const int col = A.home_pl_sel - A.home_pl_off;
				const int c = col < 0 ? 0 : (col > 2 ? 2 : col);
				const int tgt = A.home_artist_off + c;
				A.home_artist_sel = tgt < A.liked_artists.count ? tgt : A.liked_artists.count - 1;
				clamp_home_artist_sel();
				A.home_sel = 5;
			}
		}
		if (nav & INPUT_GAMEPAD_DPAD_RIGHT) {
			if (A.home_sel >= 1 && A.home_sel < 3) {
				A.home_sel++;
			} else if (A.home_sel == 4 && has_pl && A.home_pl_sel + 1 < home_pl->count) {
				A.home_pl_sel++;
				clamp_home_pl_sel();
			} else if (A.home_sel == 5 && A.home_artist_sel + 1 < A.liked_artists.count) {
				A.home_artist_sel++;
				clamp_home_artist_sel();
			}
		}
		if (nav & INPUT_GAMEPAD_DPAD_LEFT) {
			if (A.home_sel == 5) {
				if (A.home_artist_sel == 0)
					enter_sidebar();
				else {
					A.home_artist_sel--;
					clamp_home_artist_sel();
				}
			} else if (A.home_sel == 4) {
				if (A.home_pl_sel == 0)
					enter_sidebar();
				else {
					A.home_pl_sel--;
					clamp_home_pl_sel();
				}
			} else if (A.home_sel > 1) {
				A.home_sel--;
			} else {
				enter_sidebar();
			}
		}
		if ((pressed & INPUT_GAMEPAD_X) && A.home_sel == 4 && has_pl) {
			A.pl_tab = home_pl_tab;
			open_screen(SCR_PLAYLISTS);
			return;
		}
		if (pressed & INPUT_GAMEPAD_Y) {
			if (A.home_sel == 4 && has_pl) {
				const YmPlaylist *const pl = &home_pl->items[A.home_pl_sel];
				if (!pl->is_mine && pl->uid[0] && pl->kind[0])
					start_favorite_playlist(pl, !pl->is_liked);
			} else if (A.home_sel == 5 && has_artists) {
				start_favorite_artist(&A.liked_artists.items[A.home_artist_sel], 0);
			} else if (A.loaded) {
				start_favorite(&A.current, !A.current.liked);
			}
		}
		if (pressed & INPUT_GAMEPAD_A) {
			A.status[0] = '\0';
			if (A.home_sel == 0)
				open_screen(SCR_WAVE);
			else if (A.home_sel == 1)
				open_screen(SCR_LIKES);
			else if (A.home_sel == 2)
				open_screen(SCR_CHARTS);
			else if (A.home_sel == 3)
				open_screen(SCR_SEARCH);
			else if (A.home_sel == 4 && has_pl)
				open_playlist_page(&home_pl->items[A.home_pl_sel], 1);
			else if (A.home_sel == 5 && has_artists) {
				const YmArtist *const ar = &A.liked_artists.items[A.home_artist_sel];
				open_artist_page(ar->id, ar->name, 1);
			}
		}
		return;
	}

	// Artist showcase page (Layout C): favorite button (focus -1), releases row (focus 0), popular tracks (focus 1).
	if (A.screen == SCR_ARTIST) {
		if (pressed & INPUT_GAMEPAD_X) {
			if (A.artist_want_id[0])
				start_artist(A.artist_want_id, A.artist_want_name, 0);
			return;
		}
		if (pressed & INPUT_GAMEPAD_B) {
			nav_pop_back();
			return;
		}
		if (pressed & INPUT_GAMEPAD_LEFT_THUMB) {
			toggle_current_artist_fav();
			return;
		}
		if (A.artist_focus >= 0) {
			if (A.artist.album_count <= 0)
				A.artist_focus = A.artist.tracks.count > 0 ? 1 : -1;
			else if (A.artist.tracks.count <= 0)
				A.artist_focus = 0;
		}

		if (A.artist_focus == -1) {
			if (nav & INPUT_GAMEPAD_DPAD_LEFT) {
				enter_sidebar();
				return;
			}
			if (nav & INPUT_GAMEPAD_DPAD_DOWN) {
				if (A.artist.album_count > 0)
					A.artist_focus = 0;
				else if (A.artist.tracks.count > 0)
					A.artist_focus = 1;
			}
			if (pressed & INPUT_GAMEPAD_A)
				toggle_current_artist_fav();
		} else if (A.artist_focus == 0 && A.artist.album_count > 0) {
			if (nav & INPUT_GAMEPAD_DPAD_LEFT) {
				if (A.artist_alb_sel > 0)
					A.artist_alb_sel--;
				else {
					enter_sidebar();
					return;
				}
			}
			if ((nav & INPUT_GAMEPAD_DPAD_RIGHT) && A.artist_alb_sel + 1 < A.artist.album_count)
				A.artist_alb_sel++;
			if (nav & INPUT_GAMEPAD_DPAD_UP)
				A.artist_focus = -1;
			if ((nav & INPUT_GAMEPAD_DPAD_DOWN) && A.artist.tracks.count > 0)
				A.artist_focus = 1;
			if ((pressed & INPUT_GAMEPAD_A) && A.artist_alb_sel < A.artist.album_count) {
				const YmAlbum *const al = &A.artist.albums[A.artist_alb_sel];
				open_album_page(al->id, al->title, 1);
			}
		} else {
			if (nav & INPUT_GAMEPAD_DPAD_LEFT) {
				enter_sidebar();
				return;
			}
			if (nav & INPUT_GAMEPAD_DPAD_UP) {
				if (A.artist_trk_sel > 0)
					A.artist_trk_sel--;
				else if (A.artist.album_count > 0)
					A.artist_focus = 0;
				else
					A.artist_focus = -1;
			}
			if ((nav & INPUT_GAMEPAD_DPAD_DOWN) && A.artist_trk_sel + 1 < A.artist.tracks.count)
				A.artist_trk_sel++;
			if ((pressed & INPUT_GAMEPAD_A) && A.artist_trk_sel < A.artist.tracks.count)
				start_from_track_list(&A.artist.tracks, A.artist_trk_sel, screen_source_name(SCR_ARTIST), 0);
		}
		if (pressed & INPUT_GAMEPAD_Y) {
			if (A.artist_focus == 1 && A.artist.tracks.count > 0 && A.artist_trk_sel < A.artist.tracks.count)
				start_favorite(&A.artist.tracks.items[A.artist_trk_sel],
					!A.artist.tracks.items[A.artist_trk_sel].liked);
			else
				toggle_current_artist_fav();
		}
		return;
	}

	// Album detail page.
	if (A.screen == SCR_ALBUM) {
		if (nav & INPUT_GAMEPAD_DPAD_LEFT) {
			enter_sidebar();
			return;
		}
		if (pressed & INPUT_GAMEPAD_X) {
			if (A.album_want_id[0])
				start_album(A.album_want_id, A.album_want_title, 0);
			return;
		}
		if ((nav & INPUT_GAMEPAD_DPAD_UP) && A.album_sel > 0)
			A.album_sel--;
		if ((nav & INPUT_GAMEPAD_DPAD_DOWN) && A.album_sel + 1 < A.album_tracks.count)
			A.album_sel++;
		if ((pressed & INPUT_GAMEPAD_A) && A.album_sel < A.album_tracks.count)
			start_from_track_list(&A.album_tracks, A.album_sel, screen_source_name(SCR_ALBUM), 0);
		if (pressed & INPUT_GAMEPAD_Y) {
			const YmTrack *track = NULL;
			if (A.album_tracks.count > 0 && A.album_sel < A.album_tracks.count)
				track = &A.album_tracks.items[A.album_sel];
			else if (A.loaded)
				track = &A.current;
			if (track)
				start_favorite(track, !track->liked);
		}
		if (pressed & INPUT_GAMEPAD_B)
			nav_pop_back();
		return;
	}

	// Playlists hub (2-column grid + 4-way tab bar).
	if (A.screen == SCR_PLAYLISTS) {
		const int tab = (A.pl_tab >= 0 && A.pl_tab < YM_PL_COUNT) ? A.pl_tab : 0;
		const YmPlaylistList *const plist = &A.pl_cache[tab];
		if (pressed & INPUT_GAMEPAD_LEFT_THUMB) {
			set_pl_tab(tab + 1);
			return;
		}
		if (pressed & INPUT_GAMEPAD_X) {
			start_playlists(tab, 0);
			return;
		}
		if (pressed & INPUT_GAMEPAD_B) {
			A.nav_focus = 0;
			A.pl_tab_focus = 0;
			A.screen = SCR_HOME;
			return;
		}
		if (A.pl_tab_focus) {
			if (nav & INPUT_GAMEPAD_DPAD_LEFT) {
				if (tab > 0)
					set_pl_tab(tab - 1);
				else
					enter_sidebar();
			} else if (nav & INPUT_GAMEPAD_DPAD_RIGHT) {
				if (tab < YM_PL_COUNT - 1)
					set_pl_tab(tab + 1);
			} else if (pressed & INPUT_GAMEPAD_A) {
				set_pl_tab(tab + 1);
			} else if (nav & INPUT_GAMEPAD_DPAD_DOWN) {
				A.pl_tab_focus = 0;
			}
			return;
		}
		int sel = A.pl_sel[tab];
		if (sel < 0)
			sel = 0;
		if (plist->count > 0 && sel >= plist->count)
			sel = plist->count - 1;
		if (nav & INPUT_GAMEPAD_DPAD_LEFT) {
			if (plist->count == 0 || (sel % 2) == 0) {
				enter_sidebar();
				return;
			}
			sel--;
		} else if (nav & INPUT_GAMEPAD_DPAD_RIGHT) {
			if ((sel % 2) == 0 && sel + 1 < plist->count)
				sel++;
		} else if (nav & INPUT_GAMEPAD_DPAD_UP) {
			if (sel >= 2)
				sel -= 2;
			else
				A.pl_tab_focus = 1;
		} else if (nav & INPUT_GAMEPAD_DPAD_DOWN) {
			if (sel + 2 < plist->count)
				sel += 2;
			else if (plist->count > 0 && (sel / 2) < ((plist->count - 1) / 2))
				sel = plist->count - 1;
		}
		A.pl_sel[tab] = sel;
		if ((pressed & INPUT_GAMEPAD_A) && plist->count > 0 && sel < plist->count)
			open_playlist_page(&plist->items[sel], 1);
		if ((pressed & INPUT_GAMEPAD_Y) && plist->count > 0 && sel < plist->count) {
			const YmPlaylist *const pl = &plist->items[sel];
			start_favorite_playlist(pl, !pl->is_liked);
		}
		return;
	}

	// Playlist detail page.
	if (A.screen == SCR_PLAYLIST) {
		if (nav & INPUT_GAMEPAD_DPAD_LEFT) {
			enter_sidebar();
			return;
		}
		if (pressed & INPUT_GAMEPAD_X) {
			if (A.pl_want_key[0] || A.pl_want_meta.uuid[0])
				start_playlist(&A.pl_want_meta, 0);
			return;
		}
		if (pressed & INPUT_GAMEPAD_LEFT_THUMB) {
			if (!A.playlist_meta.is_mine && A.playlist_meta.uid[0] && A.playlist_meta.kind[0])
				start_favorite_playlist(&A.playlist_meta, !A.playlist_meta.is_liked);
			return;
		}
		if ((nav & INPUT_GAMEPAD_DPAD_UP) && A.playlist_sel > 0)
			A.playlist_sel--;
		if ((nav & INPUT_GAMEPAD_DPAD_DOWN) && A.playlist_sel + 1 < A.playlist_tracks.count)
			A.playlist_sel++;
		if ((pressed & INPUT_GAMEPAD_A) && A.playlist_sel < A.playlist_tracks.count)
			start_from_track_list(&A.playlist_tracks, A.playlist_sel, screen_source_name(SCR_PLAYLIST), 0);
		if (pressed & INPUT_GAMEPAD_Y) {
			const YmTrack *track = NULL;
			if (A.playlist_tracks.count > 0 && A.playlist_sel < A.playlist_tracks.count)
				track = &A.playlist_tracks.items[A.playlist_sel];
			else if (A.loaded)
				track = &A.current;
			if (track)
				start_favorite(track, !track->liked);
		}
		if (pressed & INPUT_GAMEPAD_B)
			nav_pop_back();
		return;
	}

	// Search screen: segmented category toggle (Треки | Исполнители) via LS click or ↑ from row 0.
	if (A.screen == SCR_SEARCH) {
		if (pressed & INPUT_GAMEPAD_LEFT_THUMB) {
			set_search_tab(!A.search_tab);
			return;
		}
		if (pressed & INPUT_GAMEPAD_X) {
			open_search_kb();
			return;
		}
		if (pressed & INPUT_GAMEPAD_B) {
			A.nav_focus = 0;
			A.search_tab_focus = 0;
			A.screen = SCR_HOME;
			return;
		}
		if (A.search_tab_focus) {
			if (nav & INPUT_GAMEPAD_DPAD_LEFT) {
				if (A.search_tab == 1)
					set_search_tab(0);
				else
					enter_sidebar();
			} else if (nav & INPUT_GAMEPAD_DPAD_RIGHT)
				set_search_tab(1);
			else if (pressed & INPUT_GAMEPAD_A)
				set_search_tab(!A.search_tab);
			else if (nav & INPUT_GAMEPAD_DPAD_DOWN)
				A.search_tab_focus = 0;
			return;
		}
		if (A.search_tab == 1) {
			if (nav & INPUT_GAMEPAD_DPAD_LEFT) {
				enter_sidebar();
				return;
			}
			if (nav & INPUT_GAMEPAD_DPAD_UP) {
				if (A.artist_sel > 0)
					A.artist_sel--;
				else
					A.search_tab_focus = 1;
			}
			if ((nav & INPUT_GAMEPAD_DPAD_DOWN) && A.artist_sel + 1 < A.search_artists.count)
				A.artist_sel++;
			if (pressed & INPUT_GAMEPAD_A) {
				if (A.artist_sel < A.search_artists.count) {
					const YmArtist *const ar = &A.search_artists.items[A.artist_sel];
					open_artist_page(ar->id, ar->name, 1);
				} else {
					open_search_kb();
				}
			}
			if (pressed & INPUT_GAMEPAD_Y) {
				if (A.artist_sel < A.search_artists.count) {
					const YmArtist *const ar = &A.search_artists.items[A.artist_sel];
					start_favorite_artist(ar, !liked_artists_has(ar->id));
				} else if (A.loaded) {
					start_favorite(&A.current, !A.current.liked);
				}
			}
			return;
		}
		if ((nav & INPUT_GAMEPAD_DPAD_UP) && (A.sel == 0 || A.list.count == 0)) {
			A.search_tab_focus = 1;
			return;
		}
	}

	// List screens: search (tracks tab), charts, wave, likes.
	if (nav & INPUT_GAMEPAD_DPAD_LEFT) {
		enter_sidebar();
		return;
	}
	if (pressed & INPUT_GAMEPAD_X) {
		if (A.screen == SCR_SEARCH)
			open_search_kb();
		else if (A.screen == SCR_CHARTS)
			start_charts();
		else if (A.screen == SCR_LIKES)
			start_likes();
		else
			start_wave();
		return;
	}
	if ((nav & INPUT_GAMEPAD_DPAD_UP) && A.sel > 0)
		A.sel--;
	if ((nav & INPUT_GAMEPAD_DPAD_DOWN) && A.sel + 1 < A.list.count)
		A.sel++;
	if (pressed & INPUT_GAMEPAD_A) {
		if (A.sel < A.list.count)
			start_from_list(A.sel);
		else if (A.screen == SCR_SEARCH)
			open_search_kb();
	}
	if (pressed & INPUT_GAMEPAD_Y) {
		const YmTrack *track = NULL;
		if (A.list.count > 0 && A.sel < A.list.count)
			track = &A.list.items[A.sel];
		else if (A.loaded)
			track = &A.current;
		if (track)
			start_favorite(track, !track->liked);
	}
	if (pressed & INPUT_GAMEPAD_B) {
		A.nav_focus = 0;
		A.screen = SCR_HOME;
	}
}

/* --------------------------------------------------------- job results */

static void cover_finish_queued_state(CoverState next_state)
{
	for (int i = 0; i < COVER_N; i++)
		if (A.covers[i].state == COVER_QUEUED) {
			if (next_state == COVER_FAILED) {
				cover_mark_failed(&A.covers[i]);
			} else {
				A.covers[i].state = next_state;
				if (next_state == COVER_EMPTY) {
					A.covers[i].url[0] = '\0';
					A.covers[i].fail_count = 0;
					A.covers[i].retry_after = 0.0;
				}
			}
			return;
		}
}

static void handle_finished_jobs(void)
{
	for (;;) {
		JobState state = W_IDLE;
		int aborted = 0;
		const JobKind kind = worker_take(&state, &aborted);
		if (kind == JOB_NONE)
			break;

		if (state == W_ERROR) {
			char err[256];
			worker_lock();
			snprintf(err, sizeof err, "%s", W.error);
			worker_unlock();
			if (kind == JOB_TRACK) {
				worker_lock();
				const uint32_t seq = W.job_seq;
				worker_unlock();
				if (aborted || seq != A.pending_track_seq || A.pending_act == PEND_TRACK)
					continue;
				const int was_auto = A.auto_advancing;
				A.track_loading = 0;
				A.auto_advancing = 0;
				if (was_auto && A.auto_skip_count < 3 && queue_next_index() >= 0) {
					A.auto_skip_count++;
					set_status("Пропуск недоступного трека…");
					advance_playback(1);
				} else {
					set_error("Не удалось загрузить трек");
				}
			} else if (kind == JOB_COVER) {
				cover_finish_queued_state(aborted ? COVER_EMPTY : COVER_FAILED);
			} else if (job_is_lyrics(kind)) {
				worker_lock();
				const uint32_t seq = W.job_seq;
				worker_unlock();
				if (seq == A.lyrics_req_seq) {
					if (kind == JOB_LYRICS_SEARCH) {
						if (aborted && A.lyrics_open && A.lyrics_mode == 1) {
							A.lyrics_manual_req = 1;
						} else if (aborted) {
							A.lyrics_search_state = 0;
						} else {
							A.lyrics_search_state = 3;
							snprintf(A.lyrics_search_err, sizeof A.lyrics_search_err,
								"Ошибка поиска на LRCLIB (3 попытки)");
						}
					} else {
						if (aborted && A.lyrics_open && kind == JOB_LYRICS_PICK) {
							A.lyrics_manual_req = 2;
						} else if (aborted) {
							A.lyrics_state = 0;
						} else {
							A.lyrics_state = 4;
							snprintf(A.lyrics_err, sizeof A.lyrics_err,
								"Не удалось загрузить текст (3 попытки)");
						}
					}
				}
			} else if (kind == JOB_WAVE_NEXT) {
				A.wave_advancing = 0;
				set_error("Не удалось подгрузить волну");
			} else if (kind == JOB_DISLIKE) {
				A.pending_dislike_fb_sent = 0;
				set_error("Не удалось обновить дизлайк");
			} else if (kind == JOB_PLAYLISTS || kind == JOB_PLAYLIST || kind == JOB_FAVORITE_PLAYLIST) {
				if (!aborted)
					set_error(kind == JOB_FAVORITE_PLAYLIST ? "Не удалось обновить плейлист"
															: "Не удалось загрузить плейлисты");
			} else if (kind == JOB_LIKES_BG || kind == JOB_DISLIKES_BG || kind == JOB_LIKES_ARTISTS_BG ||
				kind == JOB_PLAYLISTS_BG || kind == JOB_WAVE_PREFETCH || kind == JOB_FEEDBACK) {
				// If a foreground action cancelled a one-shot background sync, retry once the worker is idle again.
				if (aborted && kind == JOB_LIKES_BG)
					A.likes_bg_requested = 0;
				else if (aborted && kind == JOB_DISLIKES_BG)
					A.dislikes_bg_requested = 0;
				else if (aborted && kind == JOB_LIKES_ARTISTS_BG)
					A.liked_artists_bg_requested = 0;
				else if (aborted && kind == JOB_PLAYLISTS_BG)
					A.pl_bg_requested = 0;
				else if (!aborted && kind == JOB_PLAYLISTS_BG) {
					A.pl_bg_stage++;
					A.pl_bg_requested = 0;
				}
			} else if (kind == JOB_PING) {
				A.net_state = -1;
				check("api.music.yandex.net answers over https", 0);
				set_error("Нет подключения к серверу");
			} else {
				set_error("Ошибка загрузки данных");
			}
			if (!aborted)
				xsdk_log_write("ym360: job %d failed: %s", (int)kind, err);
			continue;
		}

		switch (kind) {
		case JOB_PING: {
			worker_lock();
			const int code = W.http_code;
			worker_unlock();
			A.net_state = code > 0 ? 1 : -1;
			check("api.music.yandex.net answers over https", code > 0);
			xsdk_log_write("ym360: api root HTTP %d", code);
			break;
		}
		case JOB_AUTH_CODE:
			worker_lock();
			A.code = W.devcode;
			worker_unlock();
			A.have_code = 1;
			A.next_poll_at = A.now + (A.code.interval > 0 ? A.code.interval : 5);
			A.expires_at = A.now + (A.code.expires_in > 0 ? A.code.expires_in : 900);
			A.status[0] = '\0';
			A.status_is_error = 0;
			xsdk_log_write("ym360: device code ready: %s", A.code.verification_url);
			break;
		case JOB_AUTH_POLL: {
			worker_lock();
			const int pending = W.auth_pending;
			if (!pending)
				snprintf(A.token, sizeof A.token, "%s", W.token_out);
			worker_unlock();
			if (pending) {
				A.next_poll_at = A.now + (A.code.interval > 0 ? A.code.interval : 5);
			} else {
				A.have_token = 1;
				A.have_code = 0;
				A.likes_bg_requested = 0;
				A.liked_artists_bg_requested = 0;
				A.dislikes_bg_requested = 0;
				A.pl_bg_stage = 0;
				A.pl_bg_requested = 0;
				memset(A.pl_cache, 0, sizeof A.pl_cache);
				memset(A.pl_loaded, 0, sizeof A.pl_loaded);
				memset(A.pl_sel, 0, sizeof A.pl_sel);
				A.home_pl_sel = 0;
				A.home_pl_off = 0;
				A.disliked_ids.valid = 0;
				A.disliked_ids.count = 0;
				memset(&A.wave_ctx, 0, sizeof A.wave_ctx);
				A.wave_sid_started[0] = '\0';
				A.screen = SCR_HOME;
				A.home_sel = 0;
				token_save();
				set_status("Вход выполнен");
				check("oauth device flow returned a token", 1);
			}
			break;
		}
		case JOB_SEARCH: {
			char qcopy[256];
			worker_lock();
			snprintf(qcopy, sizeof qcopy, "%s", W.query);
			if (A.screen == SCR_SEARCH) {
				A.list = W.list;
				apply_likes_to_list(&A.list);
				A.sel = 0;
				snprintf(A.search_tracks_q, sizeof A.search_tracks_q, "%s", qcopy);
			}
			worker_unlock();
			if (A.screen == SCR_SEARCH) {
				set_status("Найдено: %d %s", A.list.count, ru_tracks_word(A.list.count));
			}
			xsdk_log_write("ym360: search gave %d tracks", W.list.count);
			break;
		}
		case JOB_SEARCH_ARTISTS: {
			char qcopy[256];
			worker_lock();
			snprintf(qcopy, sizeof qcopy, "%s", W.query);
			A.search_artists = W.artists;
			A.artist_sel = 0;
			snprintf(A.search_artists_q, sizeof A.search_artists_q, "%s", qcopy);
			worker_unlock();
			if (A.screen == SCR_SEARCH && A.search_tab == 1) {
				set_status("Найдено: %d %s", A.search_artists.count, ru_artists_word(A.search_artists.count));
			}
			xsdk_log_write("ym360: artist search gave %d artists", A.search_artists.count);
			break;
		}
		case JOB_ARTIST: {
			char tid[32];
			worker_lock();
			snprintf(tid, sizeof tid, "%s", W.target_id);
			if (strcmp(tid, A.artist_want_id) == 0) {
				A.artist = W.artist_brief;
				A.artist_loaded = 1;
				if (A.artist.artist.name[0])
					snprintf(A.artist_want_name, sizeof A.artist_want_name, "%s", A.artist.artist.name);
			}
			worker_unlock();
			if (strcmp(tid, A.artist_want_id) == 0) {
				apply_likes_to_list(&A.artist.tracks);
				if (A.artist_alb_sel >= A.artist.album_count)
					A.artist_alb_sel = 0;
				if (A.artist_trk_sel >= A.artist.tracks.count)
					A.artist_trk_sel = 0;
				if (A.artist.album_count == 0)
					A.artist_focus = 1;
				A.cover_want[0] = '\0';
				A.cover_want_priority = 0;
				set_status("%s · %d %s", A.artist.artist.name[0] ? A.artist.artist.name : "Исполнитель",
					A.artist.tracks.count, ru_tracks_word(A.artist.tracks.count));
				xsdk_log_write("ym360: artist '%s' albums=%d tracks=%d", A.artist.artist.name,
					A.artist.album_count, A.artist.tracks.count);
			}
			break;
		}
		case JOB_ALBUM: {
			char tid[32];
			worker_lock();
			snprintf(tid, sizeof tid, "%s", W.target_id);
			if (strcmp(tid, A.album_want_id) == 0) {
				A.album_meta = W.album_meta;
				A.album_tracks = W.list;
				A.album_loaded = 1;
				if (A.album_meta.title[0])
					snprintf(A.album_want_title, sizeof A.album_want_title, "%s", A.album_meta.title);
			}
			worker_unlock();
			if (strcmp(tid, A.album_want_id) == 0) {
				apply_likes_to_list(&A.album_tracks);
				if (A.album_sel >= A.album_tracks.count)
					A.album_sel = 0;
				A.cover_want[0] = '\0';
				A.cover_want_priority = 0;
				set_status("%s · %d %s", A.album_meta.title[0] ? A.album_meta.title : "Альбом",
					A.album_tracks.count, ru_tracks_word(A.album_tracks.count));
				xsdk_log_write("ym360: album '%s' tracks=%d", A.album_meta.title, A.album_tracks.count);
			}
			break;
		}
		case JOB_PLAYLISTS:
		case JOB_PLAYLISTS_BG: {
			worker_lock();
			const int tab = ((int)W.pl_cat >= 0 && (int)W.pl_cat < YM_PL_COUNT) ? (int)W.pl_cat : 0;
			A.pl_cache[tab] = W.playlists;
			A.pl_loaded[tab] = 1;
			worker_unlock();
			// Cross-sync is_liked flags between "Мои" (YM_PL_MINE) and every other catalog tab.
			if (tab == YM_PL_MINE) {
				for (int t = 0; t < YM_PL_COUNT; t++) {
					if (t == YM_PL_MINE)
						continue;
					for (int i = 0; i < A.pl_cache[t].count; i++) {
						int found = 0;
						for (int j = 0; j < A.pl_cache[YM_PL_MINE].count; j++) {
							if (A.pl_cache[YM_PL_MINE].items[j].is_liked &&
								strcmp(A.pl_cache[t].items[i].key, A.pl_cache[YM_PL_MINE].items[j].key) == 0) {
								found = 1;
								break;
							}
						}
						A.pl_cache[t].items[i].is_liked = found;
					}
				}
			} else if (A.pl_loaded[YM_PL_MINE]) {
				for (int i = 0; i < A.pl_cache[tab].count; i++) {
					for (int j = 0; j < A.pl_cache[YM_PL_MINE].count; j++) {
						if (A.pl_cache[YM_PL_MINE].items[j].is_liked &&
							strcmp(A.pl_cache[tab].items[i].key, A.pl_cache[YM_PL_MINE].items[j].key) == 0) {
							A.pl_cache[tab].items[i].is_liked = 1;
							break;
						}
					}
				}
			}
			if (A.pl_sel[tab] >= A.pl_cache[tab].count)
				A.pl_sel[tab] = 0;
			if (kind == JOB_PLAYLISTS_BG) {
				A.pl_bg_stage = home_playlist_list(NULL) ? YM_PL_COUNT : (A.pl_bg_stage + 1);
				A.pl_bg_requested = 0;
			}
			clamp_home_pl_sel();
			A.cover_want[0] = '\0';
			A.cover_want_priority = 0;
			if (A.screen == SCR_PLAYLISTS && A.pl_tab == tab)
				set_status("Плейлисты · %d %s", A.pl_cache[tab].count, ru_playlists_word(A.pl_cache[tab].count));
			xsdk_log_write("ym360: playlists tab=%d gave %d", tab, A.pl_cache[tab].count);
			break;
		}
		case JOB_PLAYLIST: {
			worker_lock();
			const int match = strcmp(W.pl_req.key, A.pl_want_key) == 0 ||
				(W.playlist_meta.key[0] && strcmp(W.playlist_meta.key, A.pl_want_key) == 0);
			if (match) {
				A.playlist_meta = W.playlist_meta;
				A.playlist_tracks = W.list;
				A.playlist_loaded = 1;
				if (A.playlist_meta.title[0])
					snprintf(A.pl_want_title, sizeof A.pl_want_title, "%s", A.playlist_meta.title);
			}
			worker_unlock();
			if (match) {
				apply_likes_to_list(&A.playlist_tracks);
				if (A.playlist_sel >= A.playlist_tracks.count)
					A.playlist_sel = 0;
				A.cover_want[0] = '\0';
				A.cover_want_priority = 0;
				set_status("%s · %d %s", A.playlist_meta.title[0] ? A.playlist_meta.title : "Плейлист",
					A.playlist_tracks.count, ru_tracks_word(A.playlist_tracks.count));
				xsdk_log_write("ym360: playlist '%s' tracks=%d", A.playlist_meta.title, A.playlist_tracks.count);
			}
			break;
		}
		case JOB_CHARTS:
			worker_lock();
			A.charts_cache = W.list;
			worker_unlock();
			apply_likes_to_list(&A.charts_cache);
			if (A.screen == SCR_CHARTS) {
				A.list = A.charts_cache;
				A.sel = 0;
				set_status("Чарт обновлён · %d %s", A.list.count, ru_tracks_word(A.list.count));
			}
			xsdk_log_write("ym360: chart gave %d tracks", A.charts_cache.count);
			break;
		case JOB_LIKES:
		case JOB_LIKES_BG:
			worker_lock();
			A.likes_cache = W.list;
			A.liked_ids = W.liked_ids;
			A.likes_total = W.likes_total;
			worker_unlock();
			apply_likes_to_list(&A.charts_cache);
			apply_likes_to_list(&A.play_queue);
			apply_likes_to_list(&A.artist.tracks);
			apply_likes_to_list(&A.album_tracks);
			apply_likes_to_list(&A.playlist_tracks);
			if (A.loaded && A.liked_ids.valid)
				A.current.liked = liked_ids_has(A.current.id);
			if (A.screen == SCR_LIKES) {
				A.list = A.likes_cache;
				if (A.sel >= A.list.count)
					A.sel = A.list.count > 0 ? A.list.count - 1 : 0;
				if (kind == JOB_LIKES) {
					set_status("Мне нравится · %d %s", A.likes_total, ru_tracks_word(A.likes_total));
				}
			} else if (A.screen != SCR_HOME && A.screen != SCR_AUTH) {
				apply_likes_to_list(&A.list);
			}
			break;
		case JOB_DISLIKES_BG:
			worker_lock();
			A.disliked_ids = W.disliked_ids;
			worker_unlock();
			apply_likes_to_list(&A.charts_cache);
			apply_likes_to_list(&A.play_queue);
			apply_likes_to_list(&A.likes_cache);
			apply_likes_to_list(&A.artist.tracks);
			apply_likes_to_list(&A.album_tracks);
			apply_likes_to_list(&A.playlist_tracks);
			if (A.loaded && A.disliked_ids.valid)
				A.current.disliked = disliked_ids_has(A.current.id);
			if (A.screen != SCR_HOME && A.screen != SCR_AUTH)
				apply_likes_to_list(&A.list);
			xsdk_log_write("ym360: disliked tracks synced (%d)", A.disliked_ids.count);
			break;
		case JOB_FAVORITE: {
			worker_lock();
			const int liked = W.liked;
			worker_unlock();
			A.pending_favorite.liked = liked;
			sync_like_state(&A.pending_favorite, liked);
			if (liked && disliked_ids_has(A.pending_favorite.id)) {
				disliked_ids_set(A.pending_favorite.id, 0);
				sync_dislike_flags(A.pending_favorite.id, 0);
			}
			if (A.have_token && A.wave_mode &&
				(A.pending_favorite.wave_batch_id[0] ||
					(A.loaded && A.play_from_wave && strcmp(A.current.id, A.pending_favorite.id) == 0))) {
				const char *const sid = A.wave_ctx.use_session ? A.wave_ctx.session_id : "";
				const char *const bid = A.pending_favorite.wave_batch_id[0] ? A.pending_favorite.wave_batch_id
																			: A.play_wave_batch;
				fb_push_wave(sid, bid, liked ? YM_WFB_LIKE : YM_WFB_UNLIKE, A.pending_favorite.id,
					A.pending_favorite.album_id, 0.0);
			}
			set_status(liked ? "Добавлено в любимое" : "Убрано из любимого");
			break;
		}
		case JOB_DISLIKE: {
			worker_lock();
			const int disliked = W.disliked;
			worker_unlock();
			const int fb_sent = A.pending_dislike_fb_sent;
			A.pending_dislike_fb_sent = 0;
			const YmTrack dt = A.pending_dislike;
			disliked_ids_set(dt.id, disliked);
			sync_dislike_flags(dt.id, disliked);
			if (disliked) {
				if (dt.liked || liked_ids_has(dt.id))
					sync_like_state(&dt, 0);
				if (!fb_sent && A.have_token && A.wave_mode &&
					(dt.wave_batch_id[0] || (A.loaded && A.play_from_wave && strcmp(A.current.id, dt.id) == 0))) {
					const char *const sid = A.wave_ctx.use_session ? A.wave_ctx.session_id : "";
					const char *const bid = dt.wave_batch_id[0] ? dt.wave_batch_id : A.wave_ctx.batch_id;
					fb_push_wave(sid, bid, YM_WFB_DISLIKE, dt.id, dt.album_id, 0.0);
				}
				wave_recent_add(dt.id, dt.album_id, 1);
				const int was_current = (A.loaded && strcmp(A.current.id, dt.id) == 0) ? 1 : 0;
				if (A.wave_mode) {
					int w = 0;
					for (int i = 0; i < A.play_queue.count; i++) {
						if (strcmp(A.play_queue.items[i].id, dt.id) == 0) {
							if (i < A.queue_index)
								A.queue_index--;
							continue;
						}
						if (w != i)
							A.play_queue.items[w] = A.play_queue.items[i];
						w++;
					}
					A.play_queue.count = w;
					if (A.queue_index < 0)
						A.queue_index = 0;
					if (A.screen == SCR_WAVE) {
						A.list = A.play_queue;
						if (A.sel >= A.list.count)
							A.sel = A.list.count > 0 ? A.list.count - 1 : 0;
					}
					if (was_current) {
						if (A.queue_index < A.play_queue.count) {
							start_track_ex(&A.play_queue.items[A.queue_index], "Моя волна", 0);
						} else {
							A.queue_index = 0;
							start_wave_next();
						}
					}
				} else if (was_current && queue_next_index() >= 0) {
					skip_track(1);
				}
				set_status("Не будем рекомендовать");
			} else {
				if (A.have_token && A.wave_mode &&
					(dt.wave_batch_id[0] || (A.loaded && A.play_from_wave && strcmp(A.current.id, dt.id) == 0))) {
					const char *const sid = A.wave_ctx.use_session ? A.wave_ctx.session_id : "";
					const char *const bid = dt.wave_batch_id[0] ? dt.wave_batch_id : A.wave_ctx.batch_id;
					fb_push_wave(sid, bid, YM_WFB_UNDISLIKE, dt.id, dt.album_id, 0.0);
				}
				set_status("Убрано из «Не рекомендовать»");
			}
			break;
		}
		case JOB_LIKES_ARTISTS_BG:
			worker_lock();
			A.liked_artists = W.artists;
			A.liked_artist_ids = W.liked_artist_ids;
			A.liked_artists_total = W.liked_artists_total;
			worker_unlock();
			clamp_home_artist_sel();
			xsdk_log_write("ym360: liked artists gave %d (total %d)", A.liked_artists.count, A.liked_artists_total);
			break;
		case JOB_FAVORITE_ARTIST: {
			worker_lock();
			const int liked = W.liked;
			worker_unlock();
			sync_artist_like_state(&A.pending_fav_artist, liked);
			set_status(liked ? "Исполнитель добавлен в избранное" : "Исполнитель убран из избранного");
			break;
		}
		case JOB_FAVORITE_PLAYLIST: {
			worker_lock();
			const int liked = W.liked;
			worker_unlock();
			sync_playlist_like_state(&A.pending_fav_playlist, liked);
			set_status(liked ? "Плейлист сохранён в «Мои»" : "Плейлист убран из избранного");
			break;
		}
		case JOB_FEEDBACK:
			break;
		case JOB_WAVE:
		case JOB_WAVE_NEXT: {
			worker_lock();
			A.wave_ctx = W.wave_ctx;
			wave_filter_into(&W.list, &A.play_queue, 1);
			if (A.play_queue.count == 0 && W.list.count > 0)
				wave_filter_into(&W.list, &A.play_queue, 0);
			const int raw_n = W.list.count;
			worker_unlock();
			A.wave_advancing = 0;
			A.wave_prefetch_id[0] = '\0';
			A.wave_prefetch_retries = 0;
			if (A.screen == SCR_WAVE) {
				A.list = A.play_queue;
				A.sel = 0;
			}
			xsdk_log_write("ym360: wave gave %d/%d tracks after filter (sess=%d)", A.play_queue.count, raw_n,
				A.wave_ctx.use_session);
			if (A.play_queue.count > 0) {
				const int need_radio_started = A.wave_ctx.use_session
					? (strcmp(A.wave_sid_started, A.wave_ctx.session_id) != 0)
					: (kind == JOB_WAVE);
				if (need_radio_started && A.have_token) {
					fb_push_wave(A.wave_ctx.use_session ? A.wave_ctx.session_id : "", A.wave_ctx.batch_id,
						YM_WFB_RADIO_STARTED, "", "", 0.0);
					if (A.wave_ctx.use_session)
						snprintf(A.wave_sid_started, sizeof A.wave_sid_started, "%s", A.wave_ctx.session_id);
					else
						A.wave_sid_started[0] = '\0';
				}
				A.queue_index = 0;
				A.wave_mode = 1;
				A.auto_skip_count = 0;
				if (kind == JOB_WAVE) {
					set_status("Волна готова · %d %s", A.play_queue.count, ru_tracks_word(A.play_queue.count));
				}
				start_track_ex(&A.play_queue.items[0], "Моя волна", kind == JOB_WAVE_NEXT);
			} else if (kind == JOB_WAVE) {
				set_status("Волна пуста");
			}
			break;
		}
		case JOB_WAVE_PREFETCH: {
			if (!A.wave_mode || A.play_queue.count <= 0)
				break;
			worker_lock();
			A.wave_ctx = W.wave_ctx;
			// Drop already-played head tracks when near capacity so My Wave stays endless within YM_MAX_TRACKS.
			if (A.queue_index > 0 && A.play_queue.count + W.list.count > YM_MAX_TRACKS) {
				const int drop = A.queue_index;
				memmove(&A.play_queue.items[0], &A.play_queue.items[drop],
					(size_t)(A.play_queue.count - drop) * sizeof A.play_queue.items[0]);
				A.play_queue.count -= drop;
				A.queue_index = 0;
				if (A.screen == SCR_WAVE)
					A.sel = A.sel >= drop ? A.sel - drop : 0;
			}
			int added = 0;
			for (int i = 0; i < W.list.count && A.play_queue.count < YM_MAX_TRACKS; i++) {
				YmTrack t = W.list.items[i];
				if (!t.id[0] || disliked_ids_has(t.id) || track_list_has_id(&A.play_queue, t.id) ||
					wave_recent_has_id(t.id) || (A.loaded && strcmp(A.current.id, t.id) == 0))
					continue;
				if (A.liked_ids.valid)
					t.liked = liked_ids_has(t.id);
				t.disliked = 0;
				A.play_queue.items[A.play_queue.count++] = t;
				added++;
			}
			if (added == 0 && W.list.count > 0 && A.wave_prefetch_retries < 2) {
				// Mark duplicates in recent (in-memory) so the retry sends them in queue[] and asks for fresh ones.
				for (int i = 0; i < W.list.count; i++)
					wave_recent_add(W.list.items[i].id, W.list.items[i].album_id, 0);
				A.wave_prefetch_retries++;
				A.wave_prefetch_id[0] = '\0';
			} else if (added > 0) {
				A.wave_prefetch_retries = 0;
			}
			const int raw_n = W.list.count;
			worker_unlock();
			if (A.wave_ctx.use_session && strcmp(A.wave_sid_started, A.wave_ctx.session_id) != 0 && A.have_token) {
				fb_push_wave(A.wave_ctx.session_id, A.wave_ctx.batch_id, YM_WFB_RADIO_STARTED, "", "", 0.0);
				snprintf(A.wave_sid_started, sizeof A.wave_sid_started, "%s", A.wave_ctx.session_id);
			}
			if (added > 0 && A.screen == SCR_WAVE)
				A.list = A.play_queue;
			xsdk_log_write("ym360: wave prefetched +%d/%d tracks (queue=%d)", added, raw_n, A.play_queue.count);
			break;
		}
		case JOB_TRACK: {
			worker_lock();
			uint8_t *const payload = W.payload;
			const size_t size = W.payload_size;
			YmStream *const stream = W.stream;
			const int preview = W.preview;
			const uint32_t seq = W.job_seq;
			const YmTrack wtrack = W.track;
			W.payload = NULL;
			W.payload_size = 0;
			W.stream = NULL;
			worker_unlock();
			if (aborted || seq != A.pending_track_seq || A.pending_act == PEND_TRACK ||
				(wtrack.id[0] && strcmp(wtrack.id, A.pending_track.id) != 0)) {
				xsdk_log_write("ym360: discarding stale track payload id=%s (seq=%u want=%u)", wtrack.id,
					(unsigned)seq, (unsigned)A.pending_track_seq);
				free(payload);
				if (stream) {
					ym_stream_abort(stream);
					ym_http_stream_cancel();
					ym_stream_release(stream);
				}
				break;
			}
			const int was_auto = A.auto_advancing;
			const int play_rc = stream ? play_from_stream(&wtrack, stream, preview, A.current_source)
									   : play_from_buffer(&wtrack, payload, size, preview, A.current_source);
			if (play_rc != 0 && was_auto && A.auto_skip_count < 3 && queue_next_index() >= 0) {
				A.auto_skip_count++;
				advance_playback(1);
			}
			break;
		}
		case JOB_COVER: {
			worker_lock();
			uint32_t *const argb = W.cover_argb;
			const int cw = W.cover_w;
			const int ch = W.cover_h;
			const uint32_t acc_top = W.cover_acc_top;
			const uint32_t acc_bot = W.cover_acc_bot;
			W.cover_argb = NULL;
			W.cover_w = 0;
			W.cover_h = 0;
			worker_unlock();
			cover_finish(argb, cw, ch, acc_top, acc_bot, argb != NULL);
			free(argb);
			break;
		}
		case JOB_LYRICS:
		case JOB_LYRICS_PICK: {
			char tid[24];
			int lrc = 0;
			uint32_t seq = 0;
			worker_lock();
			snprintf(tid, sizeof tid, "%s", W.track.id);
			lrc = W.lyrics_rc;
			seq = W.job_seq;
			const int match = seq == A.lyrics_req_seq &&
				(kind == JOB_LYRICS_PICK || strcmp(tid, A.lyrics_track_id) == 0);
			if (match && lrc == 1)
				A.lyrics = W.lyrics;
			worker_unlock();
			if (match) {
				if (lrc == 1) {
					A.lyrics_state = 2;
					A.lyrics_gen++;
					A.lyrics_scroll_y = 0.0f;
					A.lyrics_scroll_init = 0;
					A.lyrics_manual_until = 0.0;
					xsdk_log_write("ym360: lyrics ready (%s, %s, %d lines)", A.lyrics.source,
						A.lyrics.synced ? "LRC" : (A.lyrics.instrumental ? "inst" : "plain"), A.lyrics.line_count);
				} else {
					A.lyrics_state = 3;
					xsdk_log_write("ym360: lyrics not found for id=%s", tid);
				}
			}
			break;
		}
		case JOB_LYRICS_SEARCH: {
			uint32_t seq = 0;
			worker_lock();
			seq = W.job_seq;
			const int match = seq == A.lyrics_req_seq;
			if (match)
				A.lyrics_hits = W.lyrics_search;
			worker_unlock();
			if (match) {
				A.lyrics_search_state = 2;
				A.lyrics_hit_sel = 0;
				xsdk_log_write("ym360: lyrics search hits=%d for '%s'", A.lyrics_hits.count, A.lyrics_query);
			}
			break;
		}
		default:
			break;
		}
	}
}

/* ---------------------------------------------------------------- main */

static void log_checks(void)
{
	xsdk_log_write("checks: %d passed, %d failed", passed_checks, failed_checks);
}

static void log_display_state(const char *tag, uint32_t width, uint32_t height)
{
	VIDEO_MODE vm;
	VIDEO_MODE rm;
	DISPLAY_INFO di;
	memset(&vm, 0, sizeof(vm));
	memset(&rm, 0, sizeof(rm));
	memset(&di, 0, sizeof(di));
	VdQueryVideoMode(&vm);
	VdQueryRealVideoMode(&rm);
	VdGetCurrentDisplayInformation(&di);
	xsdk_log_write(
		"ym360: display[%s]: buf=%ux%u vm=%ux%u(wide=%u,int=%u,hd=%u) real=%ux%u di_fb=%ux%u di_disp=%ux%u",
		tag, (unsigned)width, (unsigned)height,
		(unsigned)vm.display_width, (unsigned)vm.display_height,
		(unsigned)vm.is_widescreen, (unsigned)vm.is_interlaced, (unsigned)vm.is_hi_def,
		(unsigned)rm.display_width, (unsigned)rm.display_height,
		(unsigned)di.front_buffer_width, (unsigned)di.front_buffer_height,
		(unsigned)di.display_width, (unsigned)di.display_height);
}

static int init_title(uint32_t *width, uint32_t *height)
{
	NTSTATUS status = xsdk_gpu_open();
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("ym360: xsdk_gpu_open failed: 0x%08X", (unsigned)status);
		return -1;
	}
	// Briefly spin before sleeping on fence waits to avoid Xbox 360's ~2 ms sleep granularity.
	xsdk_gpu_set_wait_spin(500);

	// Hand the display straight from the splash into xsdk_present_open (no redundant close/reopen).
	const NTSTATUS splash = xsdk_splash_begin();
	if (!NT_SUCCESS(splash))
		xsdk_log_write("ym360: xsdk_splash_begin failed: 0x%08X", (unsigned)splash);

	status = xsdk_present_open(XSDK_DISPLAY_720P, BUFFERS, SWAP_INTERVAL, width, height);
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("ym360: xsdk_present_open failed: 0x%08X", (unsigned)status);
		xsdk_splash_end();
		(void)xsdk_gpu_close();
		return -1;
	}
	log_display_state("after_open", *width, *height);

	if (ui_init() != 0)
		goto fail_present;

	uint32_t tw = 0;
	uint32_t th = 0;
	ui_text_measure("Яндекс", 2, &tw, &th);
	check("the font measures Cyrillic", tw > 0 && th > 0);

	if (ym_http_global_init() != 0) {
		xsdk_log_write("ym360: curl_global_init failed");
		goto fail_ui;
	}
	check("curl initialises", 1);
	ym_http_set_ca("cacert.pem");

	pthread_mutex_init(&W.m, NULL);
	pthread_cond_init(&W.cv, NULL);
	fb_init();
	W.running = 1;
	W.state = W_IDLE;
	if (pthread_create(&W.thread, NULL, worker_main, NULL) != 0) {
		xsdk_log_write("ym360: worker pthread_create failed");
		pthread_cond_destroy(&W.cv);
		pthread_mutex_destroy(&W.m);
		ym_http_global_cleanup();
		goto fail_ui;
	}
	check("the network thread starts", 1);

	const int player_ok = player_init() == 0;
	if (!player_ok)
		xsdk_log_write("ym360: player init reported: %s", player_error());
	check("audio and player threads start", player_ok);

	A.bar_top = UIM_BAR;
	A.bar_bot = UIM_BAR_DARK;
	token_load();
	settings_load();
	wave_recent_load();
	A.screen = A.have_token ? SCR_HOME : SCR_AUTH;
	A.home_sel = 0;
	A.theme_pick_pending = !A.cfg.theme_chosen;
	return 0;

fail_ui:
	ui_shutdown();
fail_present:
	xsdk_present_close();
	(void)xsdk_gpu_close();
	return -1;
}

static void shutdown_title(void)
{
	ym_http_stream_cancel();
	player_shutdown();

	worker_lock();
	W.running = 0;
	W.progress.cancel = 1;
	pthread_cond_broadcast(&W.cv);
	worker_unlock();
	pthread_join(W.thread, NULL);
	free(W.payload);
	W.payload = NULL;
	if (W.stream) {
		ym_stream_release(W.stream);
		W.stream = NULL;
	}
	free(W.cover_argb);
	W.cover_argb = NULL;
	pthread_cond_destroy(&W.cv);
	pthread_mutex_destroy(&W.m);
	fb_shutdown();

	// Wait for the GPU inside ui_shutdown() before releasing cover textures.
	ui_shutdown();
	for (int i = 0; i < COVER_N; i++)
		if (A.covers[i].state == COVER_READY)
			xsdk_texture_free(&A.covers[i].tex);
	xsdk_present_close();
	const NTSTATUS status = xsdk_gpu_close();
	if (!NT_SUCCESS(status))
		xsdk_log_write("ym360: xsdk_gpu_close failed: 0x%08X", (unsigned)status);
	ym_http_global_cleanup();
}

int main(void)
{
	xsdk_log_write("ym360: a Yandex Music client (0.1.12.8)");
	uint32_t width = 0;
	uint32_t height = 0;
	if (init_title(&width, &height) != 0) {
		log_checks();
		return 1;
	}
	start_ping();

	for (frame_no = 0;; frame_no++) {
		A.now = now_seconds();
		const uint64_t rx_now = ym_http_total_rx_bytes();
		if (A.rx_last_at == 0.0) {
			A.rx_last_bytes = rx_now;
			A.rx_last_at = A.now;
		} else {
			const double dt = A.now - A.rx_last_at;
			if (dt >= 0.35) {
				const double inst = rx_now >= A.rx_last_bytes ? (double)(rx_now - A.rx_last_bytes) / dt : 0.0;
				if (inst > 0.0)
					A.rx_bps = A.rx_bps > 0.0 ? (A.rx_bps * 0.45 + inst * 0.55) : inst;
				else
					A.rx_bps *= 0.30;
				if (A.rx_bps < 512.0 && inst == 0.0)
					A.rx_bps = 0.0;
				A.rx_last_bytes = rx_now;
				A.rx_last_at = A.now;
			}
		}
		const bool guide_open = xsdk_system_ui_open();

		INPUT_STATE input = { 0 };
		uint16_t buttons = 0;
		if (!guide_open && XamInputGetState(0, 0, &input) == ERROR_SUCCESS)
			buttons = input.gamepad.buttons;
		const uint16_t pressed = (uint16_t)(buttons & (uint16_t)~previous_buttons);
		previous_buttons = buttons;
		if (kb_is_open()) {
			A.y_hold_active = 0;
			kb_update(&input.gamepad, pressed, A.now);
			A.prev_lt = 1;
			A.prev_rt = 1;
			A.ls_repeat_dir = 0;
			A.rs_seek_dir = 0;
			A.rs_skip_dir = 0;
		} else if (AN.intro_init && YM_STARTUP_ANIM && A.cfg.animations && AN.intro_t < 0.88f) {
			A.y_hold_active = 0;
			// Any button press skips the startup emblem straight into the reveal dissolve; consume during fade-out.
			if (AN.intro_t < 0.70f && pressed != 0)
				AN.intro_t = 0.70f;
		} else if (A.theme_pick_open) {
			A.y_hold_active = 0;
			const int lx = input.gamepad.thumb_lx;
			const int alx = lx < 0 ? -lx : lx;
			uint16_t tp_ls = 0;
			if (alx <= 14000) {
				A.ls_repeat_dir = 0;
			} else {
				const uint16_t dir = lx > 0 ? INPUT_GAMEPAD_DPAD_RIGHT : INPUT_GAMEPAD_DPAD_LEFT;
				if ((int)dir != A.ls_repeat_dir || A.now >= A.ls_next_dir_at) {
					tp_ls = dir;
					A.ls_next_dir_at = A.now + 0.36;
					A.ls_repeat_dir = (int)dir;
				}
			}
			theme_pick_handle_input(pressed, tp_ls);
			A.prev_lt = 1;
			A.prev_rt = 1;
			A.rs_seek_dir = 0;
			A.rs_skip_dir = 0;
		} else {
			// Exit via Xbox Guide / Aurora (Nova) — BACK no longer terminates the app.

			// LT toggles the lyrics overlay; RT opens manual lyrics search while it is open.
			const int lt = input.gamepad.left_trigger > 120;
			const int rt = input.gamepad.right_trigger > 120;
			const int lt_pressed = lt && !A.prev_lt;
			const int rt_pressed = rt && !A.prev_rt;
			A.prev_lt = lt;
			A.prev_rt = rt;
			if (lt_pressed && A.screen != SCR_AUTH) {
				A.artist_pick_open = 0;
				if (A.lyrics_open) {
					lyrics_close();
				} else {
					A.lyrics_open = 1;
					A.lyrics_mode = 0;
					A.lyrics_scroll_init = 0;
					A.lyrics_manual_until = 0.0;
					A.lyrics_scroll_y = 0.0f;
				}
			} else if (rt_pressed && A.lyrics_open && A.screen != SCR_AUTH && !A.track_loading) {
				lyrics_open_search_kb();
			} else if (rt_pressed && !A.lyrics_open && A.screen != SCR_AUTH) {
				if (A.artist_pick_open) {
					A.artist_pick_open = 0;
				} else if (A.screen == SCR_SEARCH && A.search_tab == 1 && !A.search_tab_focus &&
					A.artist_sel < A.search_artists.count) {
					const YmArtist *const ar = &A.search_artists.items[A.artist_sel];
					open_artist_page(ar->id, ar->name, 1);
				} else {
					open_artist_from_track(current_context_track());
				}
			}

			// Left analog stick drives UI navigation on the dominant axis (parallel to D-pad).
			enum { STICK_DEAD = 14000, TRACK_DEAD = 18000 };
			const int lx = input.gamepad.thumb_lx;
			const int ly = input.gamepad.thumb_ly;
			const int alx = lx < 0 ? -lx : lx;
			const int aly = ly < 0 ? -ly : ly;
			uint16_t ls_dir = 0;
			if (aly >= alx && aly > STICK_DEAD)
				ls_dir = ly > 0 ? INPUT_GAMEPAD_DPAD_UP : INPUT_GAMEPAD_DPAD_DOWN;
			else if (alx > STICK_DEAD)
				ls_dir = lx > 0 ? INPUT_GAMEPAD_DPAD_RIGHT : INPUT_GAMEPAD_DPAD_LEFT;
			uint16_t ls_nav = 0;
			if (ls_dir == 0) {
				A.ls_repeat_dir = 0;
			} else if ((int)ls_dir != A.ls_repeat_dir || A.now >= A.ls_next_dir_at) {
				ls_nav = ls_dir;
				A.ls_next_dir_at = A.now + ((int)ls_dir != A.ls_repeat_dir ? 0.34 : 0.11);
				A.ls_repeat_dir = (int)ls_dir;
			}

			// Right analog stick controls playback on the dominant axis:
			// left/right seeks by seek_step_s, down/up switches next/previous track (edge-triggered).
			const int rx = input.gamepad.thumb_rx;
			const int ry = input.gamepad.thumb_ry;
			const int arx = rx < 0 ? -rx : rx;
			const int ary = ry < 0 ? -ry : ry;
			int rs_seek = 0;
			int rs_skip = 0;
			if (A.screen != SCR_AUTH) {
				if (arx >= ary && arx > STICK_DEAD && A.loaded && !A.track_loading)
					rs_seek = rx > 0 ? 1 : -1;
				else if (ary > arx && ary > TRACK_DEAD)
					rs_skip = ry < 0 ? 1 : -1; // down = next track, up = previous track
			}
			if (rs_seek == 0) {
				A.rs_seek_dir = 0;
			} else if (rs_seek != A.rs_seek_dir || A.now >= A.rs_next_seek_at) {
				seek_by(rs_seek);
				A.rs_next_seek_at = A.now + (rs_seek != A.rs_seek_dir ? 0.34 : 0.22);
				A.rs_seek_dir = rs_seek;
			}
			if (rs_skip == 0) {
				A.rs_skip_dir = 0;
			} else if (rs_skip != A.rs_skip_dir) {
				skip_track(rs_skip);
				A.rs_skip_dir = rs_skip;
			}

			// Short tap Y likes/unlikes a track; holding Y for 1.0s dislikes/undislikes it.
			// Artist targets keep immediate press-to-toggle behavior inside handle_input().
			uint16_t pressed_ui = pressed;
			const int y_down = !guide_open && (buttons & INPUT_GAMEPAD_Y) != 0;
			if (!guide_open && (pressed & INPUT_GAMEPAD_Y) && track_y_target(&A.y_hold_track)) {
				A.y_hold_active = 1;
				A.y_hold_fired = 0;
				A.y_hold_start = A.now;
				A.y_hold_screen = A.screen;
				A.y_hold_lyrics = A.lyrics_open;
				pressed_ui = (uint16_t)(pressed_ui & (uint16_t)~INPUT_GAMEPAD_Y);
			}
			if (A.y_hold_active) {
				if (guide_open || A.screen != A.y_hold_screen || A.lyrics_open != A.y_hold_lyrics) {
					A.y_hold_active = 0;
				} else if (!y_down) {
					if (!A.y_hold_fired) {
						const int cur_liked =
							A.liked_ids.valid ? liked_ids_has(A.y_hold_track.id) : A.y_hold_track.liked;
						start_favorite(&A.y_hold_track, !cur_liked);
					}
					A.y_hold_active = 0;
				} else if (!A.y_hold_fired && (A.now - A.y_hold_start) >= 1.0) {
					A.y_hold_fired = 1;
					const int cur_dis =
						A.disliked_ids.valid ? disliked_ids_has(A.y_hold_track.id) : A.y_hold_track.disliked;
					start_dislike(&A.y_hold_track, !cur_dis);
				}
			}

			handle_input(pressed_ui, ls_nav);
		}

		char kb_buf[256];
		const int kb = kb_poll(kb_buf, sizeof kb_buf);
		if (kb == 1) {
			if (A.kb_purpose == KB_PURPOSE_LYRICS) {
				if (kb_buf[0] && A.lyrics_open)
					lyrics_request_search(kb_buf);
			} else {
				snprintf(A.query, sizeof A.query, "%s", kb_buf);
				A.search_tracks_q[0] = '\0';
				A.search_artists_q[0] = '\0';
				A.list.count = 0;
				A.sel = 0;
				A.search_artists.count = 0;
				A.artist_sel = 0;
				A.search_tab_focus = 0;
				start_search_current_tab();
			}
		}

		handle_finished_jobs();
		const PlayerState ps_now = player_state();
		if (ps_now == PLAYER_PLAYING) {
			A.end_handled = 0;
			A.err_handled = 0;
		} else if (A.loaded && !A.track_loading && !A.wave_advancing && !A.end_handled && ps_now == PLAYER_ENDED) {
			A.end_handled = 1;
			report_track_end(1);
			advance_playback(1);
		} else if (A.loaded && !A.track_loading && !A.err_handled && ps_now == PLAYER_ERROR) {
			A.err_handled = 1;
			set_error("Обрыв аудиопотока");
		}

		service_pending_action();

		if (A.screen == SCR_AUTH && A.have_code && A.now >= A.expires_at)
			A.have_code = 0;
		if (A.screen == SCR_AUTH && A.have_code && A.now >= A.next_poll_at && !worker_busy())
			start_auth_poll();

		// One-shot silent sync of liked tracks right after sign-in so hearts and "Мне нравится" populate immediately.
		if (A.have_token && A.net_state > 0 && !A.likes_bg_requested && A.pending_act == PEND_NONE && !worker_busy()) {
			A.likes_bg_requested = 1;
			submit_likes_now(JOB_LIKES_BG);
		}
		// One-shot silent sync of favorite artists right after liked tracks for the Home strip & heart badges.
		if (A.have_token && A.net_state > 0 && A.likes_bg_requested && !A.liked_artists_bg_requested &&
			A.pending_act == PEND_NONE && !worker_busy()) {
			A.liked_artists_bg_requested = 1;
			submit_likes_artists_bg_now();
		}
		// One-shot silent sync of disliked track IDs so they are badged and filtered out of My Wave.
		if (A.have_token && A.net_state > 0 && A.liked_artists_bg_requested && !A.dislikes_bg_requested &&
			A.pending_act == PEND_NONE && !worker_busy()) {
			A.dislikes_bg_requested = 1;
			submit_dislikes_bg_now();
		}

		// One-shot silent sync of playlists for the Home strip (follows home_pl_order() until non-empty).
		if (A.have_token && A.net_state > 0 && A.dislikes_bg_requested && !A.pl_bg_requested &&
			A.pl_bg_stage < YM_PL_COUNT && A.pending_act == PEND_NONE && !worker_busy()) {
			const int *const bg_order = home_pl_order();
			while (A.pl_bg_stage < YM_PL_COUNT && A.pl_loaded[bg_order[A.pl_bg_stage]]) {
				if (home_playlist_list(NULL))
					A.pl_bg_stage = YM_PL_COUNT;
				else
					A.pl_bg_stage++;
			}
			if (A.pl_bg_stage < YM_PL_COUNT) {
				A.pl_bg_requested = 1;
				submit_playlists_bg_now(bg_order[A.pl_bg_stage]);
			}
		}

		if (A.have_token && A.net_state > 0 && fb_count() > 0 && A.pending_act == PEND_NONE && !worker_busy())
			submit_feedback_now();
		lyrics_service();
		cover_service();
		wave_queue_service();

		uint32_t address = 0;
		const NTSTATUS status = xsdk_present_begin(&address, BEGIN_TIMEOUT_MS);
		if (!NT_SUCCESS(status)) {
			xsdk_log_write("ym360: xsdk_present_begin failed: 0x%08X", (unsigned)status);
			break;
		}
		// Measure animation dt right after present pacing and snap tiny ~2 ms sleep jitter to the 60 Hz vblank grid.
		A.now = now_seconds();
		if (A.prev_now == 0.0) {
			A.dt = 1.0f / 60.0f;
		} else {
			double d = A.now - A.prev_now;
			if (d < 0.0)
				d = 0.0;
			else if (d >= 0.012 && d <= 0.021)
				d = 1.0 / 60.0;
			else if (d >= 0.029 && d <= 0.037)
				d = 2.0 / 60.0;
			else if (d > 0.05)
				d = 0.05;
			A.dt = (float)d;
		}
		A.prev_now = A.now;
		if (A.loaded && !A.track_loading && ps_now == PLAYER_PLAYING)
			A.play_accum_s += (double)A.dt;
		// Re-collect the highest-priority missing artwork visible on THIS frame (never stale from prior screens).
		A.cover_want[0] = '\0';
		A.cover_want_priority = 0;
		anim_update();
		// Open the first-run theme picker once as the startup intro finishes dissolving (or immediately if off).
		if (A.theme_pick_pending && !A.theme_pick_open && !kb_is_open() && !guide_open &&
			(!YM_STARTUP_ANIM || !A.cfg.animations || AN.intro_t >= 0.88f)) {
			A.theme_pick_pending = 0;
			theme_pick_open();
		}
		ui_begin(width, height);
		if (A.screen == SCR_AUTH)
			draw_auth(width, height);
		else if (A.screen == SCR_HOME)
			draw_home(width, height);
		else if (A.screen == SCR_SETTINGS)
			draw_settings(width, height);
		else if (A.screen == SCR_ARTIST)
			draw_artist(width, height);
		else if (A.screen == SCR_PLAYLISTS)
			draw_playlists(width, height);
		else
			draw_list(width, height);
		if (AN.lyrics_vis > 0.005f && A.screen != SCR_AUTH)
			draw_lyrics(width, height);
		if (A.cfg.winter)
			draw_winter_snow_layer(0.0f, 0.0f, (float)width, (float)height, winter_flake_count(2), 0.36f, 1.25f, 1.25f,
				500u, 1);
		if (AN.pick_vis > 0.005f && A.artist_pick_count > 0 && AN.kb_vis < 0.99f)
			draw_artist_picker(width, height);
		if (AN.kb_vis > 0.005f)
			draw_keyboard(width, height);
		if (AN.theme_pick_vis > 0.005f)
			draw_theme_pick(width, height);
		draw_y_hold_indicator(width, height);
		if (AN.intro_t < 0.999f)
			draw_intro(width, height);
		ui_flush();
		if (frame_no == 1)
			check("the first frame went out", 1);
		xsdk_gpu_resolve(address, width, height, A.cfg.winter ? 0xFF050B16u : UIM_BG);
		xsdk_present_end();
		if (frame_no == 1)
			log_display_state("frame1", width, height);
	}

	shutdown_title();
	xsdk_log_write("ym360: done");
	log_checks();
	return 0;
}
