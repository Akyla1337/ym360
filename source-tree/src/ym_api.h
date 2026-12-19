// The pieces of the unofficial Yandex Music API the title needs: OAuth Device Flow, track search, and the direct
// mp3 URL behind a track's download-info. Endpoints and signing follow MarshalX/yandex-music-api (LGPL-3.0) and its
// OpenAPI reference at ym.marshal.dev/api; nothing here is an official Yandex interface.
#ifndef YM_API_H
#define YM_API_H

#include <stddef.h>
#include <stdint.h>

#include "ym_http.h"

#define YM_MAX_TRACKS 100
#define YM_MAX_TRACK_ARTISTS 6
#define YM_MAX_ARTISTS 40
#define YM_MAX_ALBUMS 24
#define YM_MAX_PLAYLISTS 40
#define YM_MAX_LIKED_IDS 4096
#define YM_MAX_LYRIC_LINES 512
#define YM_LYRIC_POOL_BYTES 32768
#define YM_MAX_LYRIC_HITS 20

typedef struct {
	char id[24];
	char name[96];
} YmArtistRef;

typedef struct {
	char device_code[160];
	char user_code[40];
	char verification_url[160];
	int expires_in;
	int interval;
} YmDeviceCode;

typedef struct {
	char id[24];
	char album_id[24];
	char title[192];
	char artist[192];
	YmArtistRef artists[YM_MAX_TRACK_ARTISTS];
	int artist_count;
	char cover_uri[320]; // host/path with %% where a size goes; empty when the track has none
	int duration_ms;
	int available;
	int liked;
	int disliked;
	int explicit_content;
	char wave_batch_id[96]; // rotor batchId that yielded this track (empty outside My Wave)
} YmTrack;

typedef struct {
	char id[24];
	char name[128];
	char cover_uri[320];
	char genres[128];
	int track_count;
	int album_count;
	int likes_count;
	int listeners;
} YmArtist;

typedef struct {
	YmArtist items[YM_MAX_ARTISTS];
	int count;
} YmArtistList;

typedef struct {
	char id[24];
	char title[192];
	char artist[192];
	char cover_uri[320];
	char genre[64];
	char type[24]; // "single", "compilation", "album", etc.
	int year;
	int track_count;
} YmAlbum;

typedef struct {
	YmTrack items[YM_MAX_TRACKS];
	int count;
} YmTrackList;

// Keep YmArtistBrief in static/heap storage (~180 KB), never on the call stack.
typedef struct {
	YmArtist artist;
	YmAlbum albums[YM_MAX_ALBUMS];
	int album_count;
	YmTrackList tracks;
} YmArtistBrief;

typedef struct {
	char ids[YM_MAX_LIKED_IDS][24];
	int count;
	int total; // full count reported by the server (may exceed YM_MAX_LIKED_IDS)
	int valid;
} YmLikedIds;

// Blocking: worker thread only. Each takes a caller buffer for the complaint when it fails.

int ym_auth_request_code(YmDeviceCode *out, char *err, size_t err_cap);

// 1 with the access token in token_out, 0 while the user hasn't confirmed yet, -1 with err set.
int ym_auth_poll(const char *device_code, char *token_out, size_t token_cap, char *err, size_t err_cap);

// 0 with the list filled (count may be 0), -1 with err set.
int ym_search_tracks(const char *token, const char *query, YmTrackList *out, char *err, size_t err_cap);

// Artist search (GET /search?type=artist); 0 with out filled (count may be 0), -1 with err set.
int ym_search_artists(const char *token, const char *query, YmArtistList *out, char *err, size_t err_cap);

// Artist page payload (GET /artists/{id}/brief-info + best-effort extra tracks from /artists/{id}/tracks).
// Returns 0 on success, -1 on failure.
int ym_artist_brief(const char *token, const char *artist_id, YmArtistBrief *out, char *err, size_t err_cap);

// Album metadata and flattened tracks (GET /albums/{id}/with-tracks). Returns 0 on success, -1 on failure.
int ym_album_with_tracks(const char *token, const char *album_id, YmAlbum *meta_out, YmTrackList *tracks_out,
	char *err, size_t err_cap);

// The week's chart (landing3/chart) as one list; 0 with the list filled, -1 with err set.
int ym_charts(const char *token, YmTrackList *out, char *err, size_t err_cap);

typedef struct {
	int use_session;      // 1 = /rotor/session/{id}, 0 = legacy /rotor/station/user:onyourwave fallback
	char session_id[128]; // radioSessionId when use_session == 1
	char batch_id[96];    // latest batchId returned by My Wave
} YmWaveCtx;

typedef enum {
	YM_WFB_RADIO_STARTED = 0,
	YM_WFB_TRACK_STARTED,
	YM_WFB_TRACK_FINISHED,
	YM_WFB_SKIP,
	YM_WFB_LIKE,
	YM_WFB_UNLIKE,
	YM_WFB_DISLIKE,
	YM_WFB_UNDISLIKE,
} YmWaveFbType;

// Fetches My Wave tracks via /rotor/session (falling back to /rotor/station/user:onyourwave).
// When fresh != 0 starts a new session; recent_ids holds up to 48 "id" or "id:album_id" keys already played/queued.
int ym_wave_fetch(const char *token, int fresh, YmWaveCtx *ctx, const char recent_ids[][48], int recent_count,
	YmTrackList *out, YmProgress *progress, char *err, size_t err_cap);

// Sends a My Wave feedback event (session endpoint when session_id is set, otherwise legacy station endpoint).
int ym_wave_feedback(const char *token, const char *session_id, const char *batch_id, YmWaveFbType type,
	const char *track_id, const char *album_id, double played_seconds, const char *timestamp_iso,
	YmProgress *progress);

// Reports a completed/skipped track listen to POST /play-audio so it counts in account history & recommendations.
int ym_play_audio(const char *token, const char *track_id, const char *album_id, const char *play_id,
	const char *from_label, int duration_s, double played_s, double end_pos_s, const char *timestamp_iso,
	YmProgress *progress);

// The user's liked ("Мне нравится") tracks: fills up to YM_MAX_TRACKS newest entries into out (when non-NULL),
// and optionally fills ids_out with up to YM_MAX_LIKED_IDS track ids and total_out with the library size.
int ym_likes_tracks(
	const char *token, YmTrackList *out, YmLikedIds *ids_out, int *total_out, char *err, size_t err_cap);

// The user's liked ("Мне нравится") artists (GET /users/{uid}/likes/artists?with-timestamps=true).
// Fills up to YM_MAX_ARTISTS into out (when non-NULL) and liked artist ids into ids_out (when non-NULL).
int ym_likes_artists(
	const char *token, YmArtistList *out, YmLikedIds *ids_out, int *total_out, char *err, size_t err_cap);

// Set an artist's server-side Yandex Music favorite state (syncs with the user's account).
int ym_artist_set_liked(const char *token, const char *artist_id, int liked, char *err, size_t err_cap);

typedef enum {
	YM_PL_PERSONAL = 0, // personal generated playlists (Плейлист дня, Премьера, Дежавю, Тайник, ...)
	YM_PL_EDITORIAL,    // Yandex editorial / new playlists (landing3)
	YM_PL_MINE,         // user's own playlists + liked playlists
	YM_PL_NEWYEAR,      // seasonal New Year / winter playlists (tags, metatags, search fallback)
	YM_PL_COUNT,
} YmPlaylistCategory;

typedef struct {
	char uid[32];        // owner uid (numeric string)
	char kind[24];       // playlist kind (numeric string)
	char uuid[64];       // playlistUuid when available
	char key[68];        // "uid:kind" (or uuid fallback)
	char title[192];
	char subtitle[192];  // preview description / description / owner
	char owner_name[96];
	char cover_uri[320]; // cover.uri / cover.itemsUri[0] / ogImage (contains %% placeholder)
	char gen_type[32];   // playlistOfTheDay, recentTracks, neverHeard, missedLikes, origin, ...
	int track_count;
	int likes_count;
	int is_mine;         // 1 when owned by the current user
	int is_liked;        // 1 when in the user's liked playlists
	YmPlaylistCategory category;
} YmPlaylist;

typedef struct {
	YmPlaylist items[YM_MAX_PLAYLISTS];
	int count;
} YmPlaylistList;

// Fetch a playlist catalog tab (personal, Yandex editorial/new, or user's own + liked).
int ym_playlists_catalog(const char *token, YmPlaylistCategory category, YmPlaylistList *out, YmProgress *progress,
	char *err, size_t err_cap);

// Fetch a single playlist's metadata and up to YM_MAX_TRACKS tracks (fetches TrackShort entries via /tracks batch
// automatically when full track objects are omitted). owner_uid+kind preferred; uuid used as fallback.
int ym_playlist_tracks(const char *token, const char *owner_uid, const char *kind, const char *uuid,
	YmPlaylist *meta_out, YmTrackList *tracks_out, YmProgress *progress, char *err, size_t err_cap);

// Set a playlist's server-side Yandex Music favorite state (POST /users/{uid}/likes/playlists/{add-multiple|remove}).
int ym_playlist_set_liked(
	const char *token, const char *owner_uid, const char *kind, int liked, char *err, size_t err_cap);

// Set a track's server-side Yandex Music favorite state (syncs with the user's account).
int ym_track_set_liked(const char *token, const char *track_id, const char *album_id, int liked, char *err,
	size_t err_cap);

// The user's disliked ("Не рекомендовать") track IDs (GET /users/{uid}/dislikes/tracks).
int ym_dislikes_tracks_ids(const char *token, YmLikedIds *ids_out, char *err, size_t err_cap);

// Set a track's server-side Yandex Music dislike ("Не рекомендовать") state.
int ym_track_set_disliked(const char *token, const char *track_id, const char *album_id, int disliked, char *err,
	size_t err_cap);

// The signed get-mp3 URL, valid for about a minute: fetch and start the download right after. preview is set to 1
// when the account only gets a preview of the track.
int ym_track_mp3_url(const char *token, const char *track_id, const char *album_id, char *url_out, size_t url_cap,
	int *preview, char *err, size_t err_cap);

typedef struct {
	int32_t time_ms; // >= 0 for synced LRC lines, -1 for plain text lines
	uint32_t offset; // NUL-terminated UTF-8 string inside YmLyrics.pool
} YmLyricLine;

// Keep YmLyrics in static/heap storage (~37 KB), never on the call stack.
typedef struct {
	int synced;       // 1 when time_ms values are LRC timestamps
	int instrumental; // 1 when the track is marked instrumental
	int line_count;
	char source[24];  // human-readable provider label ("LRCLIB" or "Яндекс")
	YmLyricLine lines[YM_MAX_LYRIC_LINES];
	char pool[YM_LYRIC_POOL_BYTES];
	size_t pool_len;
} YmLyrics;

typedef struct {
	int id;
	char title[128];
	char artist[128];
	char album[128];
	int duration_s;
	int has_synced;
	int has_plain;
	int instrumental;
} YmLyricHit;

typedef struct {
	int count;
	YmLyricHit items[YM_MAX_LYRIC_HITS];
} YmLyricSearch;

// https://cover-uri with %% replaced by size, "100x100" or "400x400".
void ym_cover_url(const char *cover_uri, const char *size, char *out, size_t cap);

// Experimental lyrics lookup: tries LRCLIB (get, then search, up to 3 attempts on transient errors) without sending
// the Yandex OAuth token, then falls back to Yandex's unsigned /tracks/{id}/supplement endpoint.
// Returns 1 when lyrics or instrumental status was found, 0 when not found, -1 on cancel or transport failure.
int ym_track_lyrics(const char *token, const YmTrack *track, YmLyrics *out, YmProgress *progress, char *err,
	size_t err_cap);

// Manual LRCLIB search (GET /api/search?q=..., up to 3 attempts, never sends Yandex OAuth token).
// Returns hit count (>= 0) on success, -1 on cancel or transport failure.
int ym_lyrics_search(const char *query, YmLyricSearch *out, YmProgress *progress, char *err, size_t err_cap);

// Fetch a specific LRCLIB record by id (GET /api/get/{id}, up to 3 attempts, never sends Yandex OAuth token).
// Returns 1 when found, 0 when empty/404, -1 on cancel or transport failure.
int ym_lyrics_get_by_id(int id, YmLyrics *out, YmProgress *progress, char *err, size_t err_cap);

#endif
