// Playback: an mp3 in memory or streamed progressively via YmStream, decoded with minimp3, resampled to the 48 kHz
// stereo the kernel's render driver takes, and fed to it from a thread of its own. The decoder runs on a dedicated
// hardware thread (separate from UI, network worker, and feeder) so the ring stays full without blocking the UI.
#ifndef YM_PLAYER_H
#define YM_PLAYER_H

#include <stddef.h>
#include <stdint.h>

typedef struct YmStream YmStream;

typedef enum {
	PLAYER_IDLE = 0, // nothing loaded
	PLAYER_PLAYING,
	PLAYER_PAUSED,
	PLAYER_ENDED, // reached the end; the buffer is still held until the next play or stop
	PLAYER_ERROR,
} PlayerState;

// Registers with the audio driver and starts the feeder and decoder threads. 0 = ok.
int player_init(void);
void player_shutdown(void);

// Takes ownership of mp3 (from malloc) and starts at its beginning; duration_hint_ms may be 0. Returns 0 when the
// decoder opened the buffer, -1 with player_error() set (the buffer is freed either way).
int player_play(uint8_t *mp3, size_t mp3_size, int duration_hint_ms);

// Takes ownership of one reference to a progressive YmStream (already buffered past ID3v2 + initial threshold, or EOF)
// and starts playback immediately using byte-level seeking (clamped to downloaded bytes until EOF). Always releases
// the passed reference on error or when the session ends.
int player_play_stream(YmStream *stream, int duration_hint_ms);

void player_pause(void);
void player_resume(void);
void player_stop(void);
// Seeks to ms (clamped to buffered bytes while streaming). Returns the actual position set in ms.
int player_seek_ms(int ms);

PlayerState player_state(void);
int player_position_ms(void);
int player_duration_ms(void);
int player_is_streaming(void); // 1 while the active session is still downloading
int player_is_buffering(void); // 1 while waiting for more network bytes to refill the ring
float player_buffered_frac(void); // 0.0..1.0 downloaded fraction (1.0 when complete or non-streaming)
int player_buffered_ms(void); // approximate max seekable position in ms (clamped to duration)
const char *player_error(void);

#endif
