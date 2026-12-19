#include "player.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "minimp3_ex.h"
#include "ym_http.h"
#include "xsdk/audio.h"
#include "xsdk/log.h"
#ifdef __XSDK__
#include "xsdk/thread.h"
#endif

enum {
	RATE = 48000, // the render driver's rate
	FRAME_SAMPLES = XSDK_AUDIO_FRAME_SAMPLES, // 256 frames a kernel audio frame holds
	RING_FRAMES = RATE * 2, // two seconds of stereo between decoder and feeder
	WIN_FRAMES = 8192, // the sliding window of decoded source frames
	REBUFFER_FRAMES = RATE / 4, // 250 ms hysteresis before resuming after a stream underrun
	STREAM_SEEK_MARGIN = 144 * 1024, // keep slightly behind download frontier (> MINIMP3_IO_SIZE 128 KB)
	SPEAKER_CHANNELS = XSDK_AUDIO_CHANNELS, // the kernel frame's layout: FL FR C LFE BL BR
};

typedef struct {
	pthread_mutex_t m;
	pthread_cond_t space; // room in the ring, or the session changed
	pthread_cond_t session; // a new session, a stop, a seek, or shutdown
	pthread_cond_t dec_idle; // signalled when decode_main drops out of an unlocked mp3dec_ex_read
	pthread_t decode_thread;
	pthread_t feeder_thread;
	int running;
	int audio_ok;
	int threads_started;

	uint32_t gen; // incremented on every session_end_locked to discard stale unlocked reads
	int active; // a session is loaded
	int paused;
	int buffering; // 1 when a streaming session is waiting for REBUFFER_FRAMES after underrun
	int in_decode; // 1 while decode_main holds P.dec outside P.m
	int open_nonblock; // 1 while opening/seeking on a stream so callbacks never block the caller
	int dec_open;
	int decoder_done; // the decoder has seen the end of the stream (or fatal stream error)
	int stream_failed; // 1 when decoder_done was triggered by stream->error
	int source_exhausted; // resampler has consumed the final sample in win after decoder_done
	int decode_interrupt; // accessed atomically to wake mp3_stream_read_cb on stop/seek

	int seek_pending;
	uint64_t seek_target_byte;

	mp3dec_ex_t dec;
	mp3dec_io_t io;
	uint8_t *mp3; // owned from player_play until the next play or shutdown
	size_t mp3_size;
	size_t mp3_pos;
	YmStream *stream; // owned ref from player_play_stream (NULL for full-buffer player_play)
	int is_stream;
	uint64_t start_offset; // byte offset of first audio frame (after ID3v2 / VBR header)
	int bitrate_kbps;

	int src_hz;
	int src_ch;

	int16_t win[WIN_FRAMES * 2]; // interleaved source frames
	int win_start; // source frame index of win[0]
	int win_len; // source frames in the window
	double src_pos; // fractional source frame the next output frame reads

	float ring[RING_FRAMES * 2]; // interleaved stereo output frames
	uint64_t ring_read; // frames the feeder has taken
	uint64_t ring_write; // frames the decoder has produced
	uint64_t position_frames; // output frames played since the last seek

	int duration_ms;
	PlayerState state;
	char error[192];
} Player;

static Player P;
// Scratch decode buffer touched exclusively by decode_main (keeps the 32 KB array off the thread stack).
static int16_t dec_tmp[WIN_FRAMES * 2];

/* ---------- helpers, all called with P.m held ---------- */

static int ring_space_locked(void)
{
	return RING_FRAMES - (int)(P.ring_write - P.ring_read);
}

static int ring_avail_locked(void)
{
	return (int)(P.ring_write - P.ring_read);
}

static void wait_decode_idle_locked(void)
{
	while (P.in_decode)
		pthread_cond_wait(&P.dec_idle, &P.m);
}

static void window_trim_locked(void)
{
	const int keep_from = (int)P.src_pos - 1; // one frame back for interpolation
	if (keep_from > P.win_start) {
		const int drop = keep_from - P.win_start;
		if (drop >= P.win_len) {
			P.win_start += P.win_len;
			P.win_len = 0;
		} else {
			memmove(P.win, P.win + (size_t)drop * (size_t)P.src_ch,
				(size_t)(P.win_len - drop) * (size_t)P.src_ch * sizeof(int16_t));
			P.win_start += drop;
			P.win_len -= drop;
		}
	}
}

// Moves window frames through the linear resampler into the ring, until the ring is full or the window runs dry.
static void resample_locked(void)
{
	int space = ring_space_locked();
	while (space > 0) {
		const int i0 = (int)P.src_pos - P.win_start;
		const double t = P.src_pos - (double)((int)P.src_pos);
		float left = 0.0f;
		float right = 0.0f;
		if (i0 >= 0 && i0 + 1 < P.win_len) {
			const float a = (float)P.win[(size_t)i0 * (size_t)P.src_ch];
			const float b = (float)P.win[(size_t)(i0 + 1) * (size_t)P.src_ch];
			left = (a + (b - a) * (float)t) / 32768.0f;
			if (P.src_ch == 2) {
				const float c = (float)P.win[(size_t)i0 * (size_t)P.src_ch + 1];
				const float d = (float)P.win[(size_t)(i0 + 1) * (size_t)P.src_ch + 1];
				right = (c + (d - c) * (float)t) / 32768.0f;
			} else {
				right = left;
			}
		} else if (P.decoder_done && i0 >= 0 && i0 < P.win_len) {
			left = (float)P.win[(size_t)i0 * (size_t)P.src_ch] / 32768.0f;
			right = P.src_ch == 2 ? (float)P.win[(size_t)i0 * (size_t)P.src_ch + 1] / 32768.0f : left;
		} else {
			break;
		}
		const uint64_t slot = P.ring_write % RING_FRAMES;
		P.ring[slot * 2] = left;
		P.ring[slot * 2 + 1] = right;
		P.ring_write++;
		P.src_pos += (double)P.src_hz / (double)RATE;
		space--;
	}
	if (P.decoder_done && ((int)P.src_pos - P.win_start) >= P.win_len)
		P.source_exhausted = 1;
}

static void stream_snapshot_locked(size_t *len_out, size_t *total_out, int *eof_out, int *err_out)
{
	size_t len = 0;
	size_t total = 0;
	int eof = 1;
	int err = 0;
	if (P.stream) {
		pthread_mutex_lock(&P.stream->m);
		len = P.stream->len;
		total = P.stream->total;
		eof = P.stream->eof;
		err = P.stream->error;
		pthread_mutex_unlock(&P.stream->m);
	}
	if (len_out)
		*len_out = len;
	if (total_out)
		*total_out = total;
	if (eof_out)
		*eof_out = eof;
	if (err_out)
		*err_out = err;
}

static size_t stream_est_total_locked(size_t len, size_t total, int eof)
{
	if (eof)
		return len;
	if (total > 0)
		return total;
	if (P.duration_ms > 0 && P.bitrate_kbps > 0) {
		const uint64_t est = P.start_offset + ((uint64_t)P.duration_ms * (uint64_t)P.bitrate_kbps) / 8ull;
		if (est > (uint64_t)len && est < 64ull * 1024ull * 1024ull)
			return (size_t)est;
	}
	return 0;
}

static void session_end_locked(void)
{
	P.gen++;
	P.active = 0;
	P.paused = 0;
	P.buffering = 0;
	P.seek_pending = 0;
	__atomic_store_n(&P.decode_interrupt, 1, __ATOMIC_RELEASE);
	if (P.stream)
		ym_stream_abort(P.stream);
	pthread_cond_broadcast(&P.session);
	pthread_cond_broadcast(&P.space);
	wait_decode_idle_locked();
	__atomic_store_n(&P.decode_interrupt, 0, __ATOMIC_RELEASE);

	P.decoder_done = 0;
	P.stream_failed = 0;
	P.source_exhausted = 0;
	if (P.dec_open) {
		mp3dec_ex_close(&P.dec);
		P.dec_open = 0;
	}
	if (P.stream) {
		ym_stream_release(P.stream);
		P.stream = NULL;
	}
	P.is_stream = 0;
	P.start_offset = 0;
	P.bitrate_kbps = 0;
	P.open_nonblock = 0;
	free(P.mp3);
	P.mp3 = NULL;
	P.mp3_size = 0;
	P.mp3_pos = 0;
	P.win_len = 0;
	P.win_start = 0;
	P.src_pos = 0.0;
	P.ring_read = 0;
	P.ring_write = 0;
	P.position_frames = 0;
	pthread_cond_broadcast(&P.session);
	pthread_cond_broadcast(&P.space);
}

/* ---------- the threads ---------- */

static void *decode_main(void *arg)
{
	(void)arg;
#ifdef __XSDK__
	// Core 1, HW thread 2: isolated from UI (0), network worker (1), and audio feeder/kernel (5/4).
	(void)xsdk_thread_move(2);
#endif
	pthread_mutex_lock(&P.m);
	while (P.running) {
		if (!P.active || (P.source_exhausted && !P.seek_pending)) {
			pthread_cond_wait(&P.session, &P.m);
			continue;
		}
		if (P.seek_pending) {
			const uint64_t target_byte = P.seek_target_byte;
			P.seek_pending = 0;
			__atomic_store_n(&P.decode_interrupt, 0, __ATOMIC_RELEASE);
			P.open_nonblock = 1;
			const int src = mp3dec_ex_seek(&P.dec, target_byte);
			P.open_nonblock = 0;
			if (src != 0)
				xsdk_log_write("player: stream seek(byte=%llu) failed: %d", (unsigned long long)target_byte, src);
			P.win_start = 0;
			P.win_len = 0;
			P.src_pos = 0.0;
			P.ring_read = 0;
			P.ring_write = 0;
			P.decoder_done = 0;
			P.stream_failed = 0;
			P.source_exhausted = 0;
			continue;
		}
		if (ring_space_locked() == 0) {
			pthread_cond_wait(&P.space, &P.m);
			continue;
		}

		window_trim_locked();
		// Decode outside P.m when pulling from minimp3 so a blocking stream read never stalls UI/feeder/stop.
		if (!P.decoder_done && P.win_len < WIN_FRAMES) {
			const int room = WIN_FRAMES - P.win_len;
			const size_t want = (size_t)room * (size_t)P.src_ch;
			const uint32_t gen = P.gen;
			YmStream *const st = P.stream;
			if (st)
				ym_stream_retain(st);
			P.in_decode = 1;
			pthread_mutex_unlock(&P.m);

			const size_t got = mp3dec_ex_read(&P.dec, dec_tmp, want);

			pthread_mutex_lock(&P.m);
			P.in_decode = 0;
			pthread_cond_broadcast(&P.dec_idle);
			if (st) {
				// Release while holding P.m? Safe because wait_decode_idle_locked already prevents
				// session_end_locked from releasing its ref until now; lock order is P.m -> st->m.
				ym_stream_release(st);
			}
			if (P.gen != gen || !P.active)
				continue;
			if (P.seek_pending)
				continue;
			if (got == 0) {
				if (P.stream) {
					int eof = 0;
					int err = 0;
					stream_snapshot_locked(NULL, NULL, &eof, &err);
					if (err) {
						P.stream_failed = 1;
						snprintf(P.error, sizeof P.error, "stream interrupted");
					}
					if (!eof && !err && !__atomic_load_n(&P.decode_interrupt, __ATOMIC_ACQUIRE)) {
						// Unexpected early 0 with neither EOF nor error (e.g. corrupt trailing frame); finish cleanly.
						P.decoder_done = 1;
					} else {
						P.decoder_done = 1;
					}
				} else {
					P.decoder_done = 1;
				}
			} else {
				const int frames = (int)(got / (size_t)P.src_ch);
				memcpy(P.win + (size_t)P.win_len * (size_t)P.src_ch, dec_tmp,
					(size_t)frames * (size_t)P.src_ch * sizeof(int16_t));
				P.win_len += frames;
			}
		}
		resample_locked();
	}
	pthread_mutex_unlock(&P.m);
	return NULL;
}

static void *feeder_main(void *arg)
{
	(void)arg;
#ifdef __XSDK__
	// Core 2, HW thread 5: beside the kernel audio driver (4), away from decode/net/UI spikes.
	(void)xsdk_thread_move(5);
#endif
	for (;;) {
		float *frame = NULL;
		const NTSTATUS status = xsdk_audio_next_frame(500, &frame);
		if (!NT_SUCCESS(status)) {
			pthread_mutex_lock(&P.m);
			const int keep = P.running;
			pthread_mutex_unlock(&P.m);
			if (!keep)
				break;
			continue;
		}
		pthread_mutex_lock(&P.m);
		const int keep = P.running;
		int played = 0;
		if (P.active && !P.paused) {
			const int avail = ring_avail_locked();
			if (P.buffering) {
				if (avail >= REBUFFER_FRAMES || P.source_exhausted)
					P.buffering = 0;
			} else if (avail == 0 && !P.source_exhausted && P.is_stream) {
				P.buffering = 1;
			}
			if (!P.buffering) {
				played = avail < FRAME_SAMPLES ? avail : FRAME_SAMPLES;
				for (int i = 0; i < played; i++) {
					const uint64_t slot = (P.ring_read + (uint64_t)i) % RING_FRAMES;
					const float left = P.ring[slot * 2];
					const float right = P.ring[slot * 2 + 1];
					// xsdk audio frames are planar: 256 samples for channel 0, then channel 1, and so on.
					frame[XSDK_AUDIO_FRONT_LEFT * FRAME_SAMPLES + i] = left;
					frame[XSDK_AUDIO_FRONT_RIGHT * FRAME_SAMPLES + i] = right;
				}
				P.ring_read += (uint64_t)played;
				P.position_frames += (uint64_t)played;
			}
			if (P.source_exhausted && ring_avail_locked() == 0 && P.state == PLAYER_PLAYING) {
				P.buffering = 0;
				P.state = P.stream_failed ? PLAYER_ERROR : PLAYER_ENDED;
			}
			pthread_cond_broadcast(&P.space);
		}
		// Every channel is planar; zero each unused sample, including center/surround/LFE, every frame.
		for (int c = 0; c < SPEAKER_CHANNELS; c++)
			for (int i = played; i < FRAME_SAMPLES; i++)
				frame[c * FRAME_SAMPLES + i] = 0.0f;
		for (int c = XSDK_AUDIO_CENTER; c < SPEAKER_CHANNELS; c++)
			for (int i = 0; i < played; i++)
				frame[c * FRAME_SAMPLES + i] = 0.0f;
		pthread_mutex_unlock(&P.m);
		xsdk_audio_queue_frame();
		if (!keep)
			break;
	}
	return NULL;
}

/* ---------- minimp3 I/O callbacks ---------- */

static size_t mp3_read_cb(void *buf, size_t size, void *user)
{
	Player *const p = user;
	const size_t avail = p->mp3_size - p->mp3_pos;
	if (size > avail)
		size = avail;
	memcpy(buf, p->mp3 + p->mp3_pos, size);
	p->mp3_pos += size;
	return size;
}

static int mp3_seek_cb(uint64_t position, void *user)
{
	Player *const p = user;
	if (position > p->mp3_size)
		return -1;
	p->mp3_pos = (size_t)position;
	return 0;
}

// minimp3_ex treats ANY short read (returned < size) as EOF! Therefore keep waiting for bytes until the entire
// request is satisfied, or the stream finishes (eof/error/aborted) or a stop/seek interrupt fires.
static size_t mp3_stream_read_cb(void *buf, size_t size, void *user)
{
	Player *const p = user;
	YmStream *const s = p->stream;
	if (!s || size == 0)
		return 0;
	uint8_t *const dst = buf;
	size_t copied = 0;
	pthread_mutex_lock(&s->m);
	while (copied < size) {
		if (p->mp3_pos < s->len) {
			size_t chunk = s->len - p->mp3_pos;
			if (chunk > size - copied)
				chunk = size - copied;
			memcpy(dst + copied, s->buf + p->mp3_pos, chunk);
			p->mp3_pos += chunk;
			copied += chunk;
			continue;
		}
		if (p->open_nonblock || s->eof || s->error || s->aborted ||
			__atomic_load_n(&p->decode_interrupt, __ATOMIC_ACQUIRE)) {
			break;
		}
		pthread_cond_wait(&s->data_cv, &s->m);
	}
	pthread_mutex_unlock(&s->m);
	return copied;
}

static int mp3_stream_seek_cb(uint64_t position, void *user)
{
	Player *const p = user;
	YmStream *const s = p->stream;
	if (!s)
		return -1;
	pthread_mutex_lock(&s->m);
	const size_t len = s->len;
	pthread_mutex_unlock(&s->m);
	if (position > (uint64_t)len)
		return -1;
	p->mp3_pos = (size_t)position;
	return 0;
}

/* ---------- the public face ---------- */

int player_init(void)
{
	memset(&P, 0, sizeof P);
	P.state = PLAYER_IDLE;
	pthread_mutex_init(&P.m, NULL);
	pthread_cond_init(&P.space, NULL);
	pthread_cond_init(&P.session, NULL);
	pthread_cond_init(&P.dec_idle, NULL);

	const NTSTATUS status = xsdk_audio_open(0);
	if (!NT_SUCCESS(status)) {
		xsdk_log_write("player: xsdk_audio_open failed: 0x%08X", (unsigned)status);
		snprintf(P.error, sizeof P.error, "audio open failed: 0x%08X", (unsigned)status);
		P.audio_ok = 0;
	} else {
		P.audio_ok = 1;
	}
	P.running = 1;
	if (P.audio_ok) {
		if (pthread_create(&P.decode_thread, NULL, decode_main, NULL) != 0 ||
			pthread_create(&P.feeder_thread, NULL, feeder_main, NULL) != 0) {
			xsdk_log_write("player: pthread_create failed");
			snprintf(P.error, sizeof P.error, "threads failed");
			P.running = 0;
			return -1;
		}
		P.threads_started = 1;
	}
	return P.audio_ok ? 0 : -1;
}

void player_shutdown(void)
{
	pthread_mutex_lock(&P.m);
	P.running = 0;
	session_end_locked();
	pthread_cond_broadcast(&P.session);
	pthread_cond_broadcast(&P.space);
	pthread_mutex_unlock(&P.m);

	if (P.audio_ok)
		xsdk_audio_close(); // a feeder waiting in next_frame returns STATUS_INVALID_HANDLE
	if (P.threads_started) {
		pthread_join(P.decode_thread, NULL);
		pthread_join(P.feeder_thread, NULL);
	}
	pthread_cond_destroy(&P.dec_idle);
	pthread_cond_destroy(&P.session);
	pthread_cond_destroy(&P.space);
	pthread_mutex_destroy(&P.m);
}

static void finish_open_locked(int duration_hint_ms, const char *mode)
{
	P.dec_open = 1;
	P.start_offset = P.dec.start_offset;
	P.bitrate_kbps = P.dec.info.bitrate_kbps;
	P.src_hz = P.dec.info.hz;
	P.src_ch = P.dec.info.channels;
	if (P.src_hz <= 0 || P.src_hz > 192000) {
		xsdk_log_write("player: FAIL: decoder reported hz %d, assuming 44100", P.src_hz);
		P.src_hz = 44100;
	}
	if (P.src_ch != 1 && P.src_ch != 2) {
		xsdk_log_write("player: FAIL: decoder reported %d channels, assuming 2", P.src_ch);
		P.src_ch = 2;
	}
	if (P.src_ch == 1)
		xsdk_log_write("player: mono mp3: the right channel repeats the left in the resampler");

	if (P.dec.samples && P.src_hz > 0)
		P.duration_ms = (int)((P.dec.samples * 1000ull) / ((uint64_t)P.src_hz * (uint64_t)P.src_ch));
	else
		P.duration_ms = duration_hint_ms;
	P.active = 1;
	P.paused = 0;
	P.buffering = 0;
	P.state = PLAYER_PLAYING;
	P.error[0] = '\0';
	xsdk_log_write("player: %s start, %d Hz, %d ch, %d kbps, %d ms (off=%llu)", mode, P.src_hz, P.src_ch,
		P.bitrate_kbps, P.duration_ms, (unsigned long long)P.start_offset);
	pthread_cond_broadcast(&P.session);
}

int player_play(uint8_t *mp3, size_t mp3_size, int duration_hint_ms)
{
	if (!P.audio_ok) {
		free(mp3);
		return -1;
	}
	pthread_mutex_lock(&P.m);
	session_end_locked();

	P.mp3 = mp3;
	P.mp3_size = mp3_size;
	P.mp3_pos = 0;
	P.io.read = mp3_read_cb;
	P.io.seek = mp3_seek_cb;
	P.io.read_data = &P;
	P.io.seek_data = &P;
	memset(&P.dec, 0, sizeof P.dec);
	const int rc = mp3dec_ex_open_cb(&P.dec, &P.io, MP3D_SEEK_TO_SAMPLE);
	if (rc != 0) {
		xsdk_log_write("player: mp3dec_ex_open_cb failed: %d", rc);
		snprintf(P.error, sizeof P.error, "mp3 open failed: %d", rc);
		P.state = PLAYER_ERROR;
		session_end_locked();
		pthread_mutex_unlock(&P.m);
		return -1;
	}
	finish_open_locked(duration_hint_ms, "buffer");
	pthread_mutex_unlock(&P.m);
	return 0;
}

int player_play_stream(YmStream *stream, int duration_hint_ms)
{
	if (!stream)
		return -1;
	if (!P.audio_ok) {
		ym_stream_release(stream);
		return -1;
	}
	pthread_mutex_lock(&P.m);
	session_end_locked();

	P.stream = stream;
	P.is_stream = 1;
	P.mp3_pos = 0;
	P.open_nonblock = 1;
	P.io.read = mp3_stream_read_cb;
	P.io.seek = mp3_stream_seek_cb;
	P.io.read_data = &P;
	P.io.seek_data = &P;
	memset(&P.dec, 0, sizeof P.dec);
	// MP3D_DO_NOT_SCAN is mandatory for streaming: otherwise minimp3 scans to EOF on CBR files without a VBR tag.
	const int rc = mp3dec_ex_open_cb(&P.dec, &P.io, MP3D_SEEK_TO_BYTE | MP3D_DO_NOT_SCAN);
	P.open_nonblock = 0;
	if (rc != 0) {
		xsdk_log_write("player: stream mp3dec_ex_open_cb failed: %d", rc);
		snprintf(P.error, sizeof P.error, "mp3 stream open failed: %d", rc);
		P.state = PLAYER_ERROR;
		session_end_locked();
		pthread_mutex_unlock(&P.m);
		return -1;
	}
	finish_open_locked(duration_hint_ms, "stream");
	pthread_mutex_unlock(&P.m);
	return 0;
}

void player_pause(void)
{
	pthread_mutex_lock(&P.m);
	if (P.active && P.state == PLAYER_PLAYING) {
		P.paused = 1;
		P.state = PLAYER_PAUSED;
	}
	pthread_mutex_unlock(&P.m);
}

void player_resume(void)
{
	pthread_mutex_lock(&P.m);
	if (P.active && P.state == PLAYER_PAUSED) {
		P.paused = 0;
		P.state = PLAYER_PLAYING;
		pthread_cond_broadcast(&P.space);
	}
	pthread_mutex_unlock(&P.m);
}

void player_stop(void)
{
	pthread_mutex_lock(&P.m);
	session_end_locked();
	P.state = PLAYER_IDLE;
	pthread_mutex_unlock(&P.m);
}

int player_seek_ms(int ms)
{
	pthread_mutex_lock(&P.m);
	if (!P.active) {
		pthread_mutex_unlock(&P.m);
		return 0;
	}
	if (ms < 0)
		ms = 0;
	if (P.duration_ms > 0 && ms > P.duration_ms)
		ms = P.duration_ms;

	if (P.is_stream && P.stream) {
		size_t len = 0;
		size_t total = 0;
		int eof = 0;
		stream_snapshot_locked(&len, &total, &eof, NULL);
		const size_t est_total = stream_est_total_locked(len, total, eof);
		uint64_t target_byte = P.start_offset;
		if (ms > 0) {
			if (est_total > (size_t)P.start_offset && P.duration_ms > 0) {
				const uint64_t audio_bytes = (uint64_t)est_total - P.start_offset;
				target_byte = P.start_offset + ((uint64_t)ms * audio_bytes) / (uint64_t)P.duration_ms;
			} else if (P.bitrate_kbps > 0) {
				target_byte = P.start_offset + ((uint64_t)ms * (uint64_t)P.bitrate_kbps) / 8ull;
			} else {
				target_byte = P.start_offset;
			}
		}
		// Clamp strictly inside already-downloaded bytes (leave room for MINIMP3_IO_SIZE while still downloading).
		const int cur_ms = (int)(P.position_frames / 48ull);
		const int req_ms = ms;
		const size_t margin = eof ? 4096u : (size_t)STREAM_SEEK_MARGIN;
		const uint64_t safe_end = len > margin ? (uint64_t)(len - margin) : P.start_offset;
		const uint64_t max_byte = safe_end > P.start_offset ? safe_end : P.start_offset;
		if (ms > 0 && target_byte > max_byte) {
			target_byte = max_byte;
			if (est_total > (size_t)P.start_offset && P.duration_ms > 0) {
				const uint64_t audio_bytes = (uint64_t)est_total - P.start_offset;
				ms = (int)(((target_byte - P.start_offset) * (uint64_t)P.duration_ms) / audio_bytes);
			} else if (P.bitrate_kbps > 0) {
				ms = (int)(((target_byte - P.start_offset) * 8ull) / (uint64_t)P.bitrate_kbps);
			} else {
				ms = cur_ms;
			}
			// Never jump backward when the user asked to seek forward into still-downloading audio.
			if (req_ms > cur_ms && ms <= cur_ms) {
				pthread_mutex_unlock(&P.m);
				return cur_ms;
			}
		}
		if (target_byte > (uint64_t)len)
			target_byte = (uint64_t)len;

		P.seek_pending = 1;
		P.seek_target_byte = target_byte;
		P.position_frames = (uint64_t)ms * 48ull;
		P.win_start = 0;
		P.win_len = 0;
		P.src_pos = 0.0;
		P.ring_read = 0;
		P.ring_write = 0;
		P.buffering = 0;
		P.decoder_done = 0;
		P.stream_failed = 0;
		P.source_exhausted = 0;
		__atomic_store_n(&P.decode_interrupt, 1, __ATOMIC_RELEASE);
		ym_stream_broadcast(P.stream);
		if (P.state == PLAYER_ENDED || P.state == PLAYER_ERROR) {
			P.paused = 0;
			P.state = PLAYER_PLAYING;
		}
		pthread_cond_broadcast(&P.session);
		pthread_cond_broadcast(&P.space);
		pthread_mutex_unlock(&P.m);
		return ms;
	}

	// Non-streaming full-buffer session: wait for any unlocked read to finish before touching P.dec.
	wait_decode_idle_locked();
	const uint64_t target = (uint64_t)ms * (uint64_t)P.src_hz * (uint64_t)P.src_ch / 1000ull;
	P.win_start = 0;
	P.win_len = 0;
	P.src_pos = 0.0;
	P.ring_read = 0;
	P.ring_write = 0;
	P.position_frames = (uint64_t)ms * 48ull; // output frames: 48 a ms at 48 kHz
	if (P.dec.samples && target >= P.dec.samples) {
		P.decoder_done = 1;
		P.source_exhausted = 1;
	} else {
		if (mp3dec_ex_seek(&P.dec, target) != 0)
			xsdk_log_write("player: mp3dec_ex_seek(%d ms) failed", ms);
		P.decoder_done = 0;
		P.source_exhausted = 0;
	}
	if (P.state == PLAYER_ENDED) {
		P.paused = 0;
		P.state = PLAYER_PLAYING;
	}
	pthread_cond_broadcast(&P.session);
	pthread_cond_broadcast(&P.space);
	pthread_mutex_unlock(&P.m);
	return ms;
}

PlayerState player_state(void)
{
	pthread_mutex_lock(&P.m);
	const PlayerState s = P.state;
	pthread_mutex_unlock(&P.m);
	return s;
}

int player_position_ms(void)
{
	pthread_mutex_lock(&P.m);
	const int ms = (int)(P.position_frames / 48ull);
	pthread_mutex_unlock(&P.m);
	return ms;
}

int player_duration_ms(void)
{
	pthread_mutex_lock(&P.m);
	const int ms = P.duration_ms;
	pthread_mutex_unlock(&P.m);
	return ms;
}

int player_is_streaming(void)
{
	pthread_mutex_lock(&P.m);
	int streaming = 0;
	if (P.active && P.is_stream && P.stream) {
		int eof = 0;
		stream_snapshot_locked(NULL, NULL, &eof, NULL);
		streaming = !eof;
	}
	pthread_mutex_unlock(&P.m);
	return streaming;
}

int player_is_buffering(void)
{
	pthread_mutex_lock(&P.m);
	const int b = (P.active && P.state == PLAYER_PLAYING && P.buffering) ? 1 : 0;
	pthread_mutex_unlock(&P.m);
	return b;
}

float player_buffered_frac(void)
{
	pthread_mutex_lock(&P.m);
	float frac = 1.0f;
	if (P.active && P.is_stream && P.stream) {
		size_t len = 0;
		size_t total = 0;
		int eof = 0;
		stream_snapshot_locked(&len, &total, &eof, NULL);
		if (!eof) {
			const size_t est = stream_est_total_locked(len, total, eof);
			if (est > 0) {
				frac = (float)((double)len / (double)est);
				if (frac < 0.0f)
					frac = 0.0f;
				else if (frac > 1.0f)
					frac = 1.0f;
			} else {
				frac = 0.0f;
			}
		}
	}
	pthread_mutex_unlock(&P.m);
	return frac;
}

int player_buffered_ms(void)
{
	pthread_mutex_lock(&P.m);
	int bms = P.duration_ms;
	if (P.active && P.is_stream && P.stream) {
		size_t len = 0;
		size_t total = 0;
		int eof = 0;
		stream_snapshot_locked(&len, &total, &eof, NULL);
		if (!eof) {
			const size_t est = stream_est_total_locked(len, total, eof);
			const size_t margin = (size_t)STREAM_SEEK_MARGIN;
			const uint64_t usable = len > margin ? (uint64_t)(len - margin) : P.start_offset;
			const uint64_t rel = usable > P.start_offset ? (usable - P.start_offset) : 0ull;
			if (est > (size_t)P.start_offset && P.duration_ms > 0) {
				bms = (int)((rel * (uint64_t)P.duration_ms) / ((uint64_t)est - P.start_offset));
			} else if (P.bitrate_kbps > 0) {
				bms = (int)((rel * 8ull) / (uint64_t)P.bitrate_kbps);
			} else {
				bms = 0;
			}
			if (P.duration_ms > 0 && bms > P.duration_ms)
				bms = P.duration_ms;
		}
	}
	pthread_mutex_unlock(&P.m);
	return bms;
}

const char *player_error(void)
{
	return P.error;
}
