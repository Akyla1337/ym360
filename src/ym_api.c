#include "ym_api.h"

#include <mbedtls/md5.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "xsdk/log.h"
#include "ym_http.h"

enum {
	// The library's defaults: the public OAuth credentials of Yandex Music's Android app.
	DEVICE_ID_CHARS = 10,
	MD5_BYTES = 16,
};

static const char OAUTH_DEVICE_CODE_URL[] = "https://oauth.yandex.ru/device/code";
static const char OAUTH_TOKEN_URL[] = "https://oauth.yandex.ru/token";
static const char API_BASE[] = "https://api.music.yandex.net";
static const char CLIENT_ID[] = "23cabbbdc6cd418abb4b39c32c41195d";
static const char CLIENT_SECRET[] = "53bc75238f0c4d08a118e51fe9203300";
static const char SIGN_SALT[] = "XGRlBW9FXlekgbPrRHuSiA";

static void set_err(char *err, size_t cap, const char *what, const YmBuffer *b)
{
	if (!err || !cap)
		return;
	if (b && b->error[0])
		snprintf(err, cap, "%s: %s", what, b->error);
	else if (b && b->http_code)
		snprintf(err, cap, "%s: HTTP %d", what, b->http_code);
	else
		snprintf(err, cap, "%s", what);
}

// Percent-encodes UTF-8 query text for a query string.
static void url_encode(const char *in, char *out, size_t cap)
{
	static const char hex[] = "0123456789ABCDEF";
	size_t o = 0;
	for (const unsigned char *p = (const unsigned char *)in; *p && o + 4 < cap; p++) {
		const unsigned char c = *p;
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
			c == '_' || c == '.' || c == '~') {
			out[o++] = (char)c;
		} else {
			out[o++] = '%';
			out[o++] = hex[c >> 4];
			out[o++] = hex[c & 15];
		}
	}
	out[o] = '\0';
}

// A string field of a JSON object, "" where absent; numbers come back formatted, as track ids arrive both ways.
static void json_str(const cJSON *obj, const char *key, char *out, size_t cap)
{
	out[0] = '\0';
	const cJSON *const item = cJSON_GetObjectItemCaseSensitive((cJSON *)obj, key);
	if (!item)
		return;
	if (cJSON_IsString(item) && item->valuestring)
		snprintf(out, cap, "%s", item->valuestring);
	else if (cJSON_IsNumber(item))
		snprintf(out, cap, "%.0f", item->valuedouble);
}

static int json_int(const cJSON *obj, const char *key, int fallback)
{
	const cJSON *const item = cJSON_GetObjectItemCaseSensitive((cJSON *)obj, key);
	return cJSON_IsNumber(item) ? (int)item->valuedouble : fallback;
}

static int json_bool(const cJSON *obj, const char *key, int fallback)
{
	const cJSON *const item = cJSON_GetObjectItemCaseSensitive((cJSON *)obj, key);
	if (cJSON_IsBool(item))
		return cJSON_IsTrue(item) ? 1 : 0;
	return fallback;
}

// The OAuth endpoints answer flat and in snake_case (checked against oauth.yandex.ru, 2026-12-07), while the
// library's OpenAPI page shows a result wrapper and camelCase names: take whichever is there.
static void json_str2(const cJSON *obj, const char *key_a, const char *key_b, char *out, size_t cap)
{
	json_str(obj, key_a, out, cap);
	if (!out[0])
		json_str(obj, key_b, out, cap);
}

static int json_int2(const cJSON *obj, const char *key_a, const char *key_b, int fallback)
{
	const cJSON *const item = cJSON_GetObjectItemCaseSensitive((cJSON *)obj, key_a);
	if (cJSON_IsNumber(item))
		return (int)item->valuedouble;
	return json_int(obj, key_b, fallback);
}

// Where a wrapped answer's payload sits: under "result" when there is one, at the root when the endpoint is flat.
static const cJSON *payload_of(const cJSON *root)
{
	const cJSON *const result = cJSON_GetObjectItemCaseSensitive((cJSON *)root, "result");
	return cJSON_IsObject(result) ? result : root;
}

static cJSON *parse_body(YmBuffer *b, char *err, size_t err_cap, const char *what)
{
	if (!b->data) {
		if (err && err_cap)
			snprintf(err, err_cap, "%s: empty response", what);
		return NULL;
	}
	cJSON *const root = cJSON_Parse((const char *)b->data);
	if (!root && err && err_cap)
		snprintf(err, err_cap, "%s: bad JSON", what);
	return root;
}

int ym_auth_request_code(YmDeviceCode *out, char *err, size_t err_cap)
{
	static const char alphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
	char device_id[DEVICE_ID_CHARS + 1];
	// Good enough for a device identifier: the clock and a linear walk, not a secret.
	uint32_t seed = 0x9E3779B9u;
	for (int i = 0; i < DEVICE_ID_CHARS; i++) {
		seed = seed * 1664525u + 1013904223u;
		device_id[i] = alphabet[seed % (sizeof alphabet - 1)];
	}
	device_id[DEVICE_ID_CHARS] = '\0';

	char form[256];
	snprintf(form, sizeof form, "client_id=%s&device_id=%s&device_name=Xbox360", CLIENT_ID, device_id);

	YmBuffer body = { 0 };
	if (ym_http_post_form(OAUTH_DEVICE_CODE_URL, form, &body) != 0) {
		set_err(err, err_cap, "device/code", &body);
		ym_buffer_free(&body);
		return -1;
	}
	cJSON *const root = parse_body(&body, err, err_cap, "device/code");
	if (!root) {
		ym_buffer_free(&body);
		return -1;
	}
	// The answer is flat ({"device_code": ...}); keep a snippet of anything unexpected for the log.
	const cJSON *const payload = payload_of(root);
	json_str2(payload, "device_code", "deviceCode", out->device_code, sizeof out->device_code);
	json_str2(payload, "user_code", "userCode", out->user_code, sizeof out->user_code);
	json_str2(payload, "verification_url", "verificationUrl", out->verification_url,
		sizeof out->verification_url);
	out->expires_in = json_int2(payload, "expires_in", "expiresIn", 300);
	out->interval = json_int2(payload, "interval", "interval", 5);
	int rc = -1;
	if (out->device_code[0] && out->user_code[0]) {
		rc = 0;
	} else if (err && err_cap) {
		const int shown = body.len < 200 ? (int)body.len : 200;
		snprintf(err, err_cap, "device/code: no code, answer: %.*s", shown,
			body.data ? (const char *)body.data : "");
	}
	ym_buffer_free(&body);
	cJSON_Delete(root);
	return rc;
}

int ym_auth_poll(const char *device_code, char *token_out, size_t token_cap, char *err, size_t err_cap)
{
	char form[512];
	snprintf(form, sizeof form, "grant_type=device_code&code=%s&client_id=%s&client_secret=%s", device_code,
		CLIENT_ID, CLIENT_SECRET);

	YmBuffer body = { 0 };
	if (ym_http_post_form(OAUTH_TOKEN_URL, form, &body) != 0) {
		set_err(err, err_cap, "token", &body);
		ym_buffer_free(&body);
		return -1;
	}
	if (body.http_code != 200 && body.data && strstr((const char *)body.data, "authorization_pending")) {
		ym_buffer_free(&body);
		return 0;
	}
	if (body.http_code != 200 || !body.data) {
		set_err(err, err_cap, "token", &body);
		// The body often carries OAuth's own words: surface them.
		if (err && err_cap && body.data && body.len < 300)
			snprintf(err, err_cap, "token: HTTP %d %s", body.http_code, (const char *)body.data);
		ym_buffer_free(&body);
		return -1;
	}
	cJSON *const root = parse_body(&body, err, err_cap, "token");
	if (!root) {
		ym_buffer_free(&body);
		return -1;
	}
	const cJSON *const payload = payload_of(root);
	char token[512] = { 0 };
	json_str2(payload, "access_token", "accessToken", token, sizeof token);
	cJSON_Delete(root);
	ym_buffer_free(&body);
	if (!token[0]) {
		if (err && err_cap)
			snprintf(err, err_cap, "token: no access token in the answer");
		return -1;
	}
	snprintf(token_out, token_cap, "%s", token);
	return 1;
}

// One track object of a list answer into t; -1 when it carries no id.
// api.music.yandex.net uses camelCase (coverUri, durationMs), while MarshalX's Python models use snake_case;
// accept both so either shape parses cleanly.
static int ascii_ieq(const char *a, const char *b)
{
	if (!a || !b)
		return 0;
	while (*a && *b) {
		unsigned char ca = (unsigned char)*a++;
		unsigned char cb = (unsigned char)*b++;
		if (ca >= 'A' && ca <= 'Z')
			ca = (unsigned char)(ca - 'A' + 'a');
		if (cb >= 'A' && cb <= 'Z')
			cb = (unsigned char)(cb - 'A' + 'a');
		if (ca != cb)
			return 0;
	}
	return *a == *b;
}

static int track_fill(const cJSON *item, YmTrack *t)
{
	memset(t, 0, sizeof *t);
	json_str(item, "id", t->id, sizeof t->id);
	if (!t->id[0])
		return -1;
	json_str(item, "title", t->title, sizeof t->title);
	json_str2(item, "coverUri", "cover_uri", t->cover_uri, sizeof t->cover_uri);
	if (!t->cover_uri[0])
		json_str2(item, "ogImage", "og_image", t->cover_uri, sizeof t->cover_uri);
	t->duration_ms = json_int2(item, "durationMs", "duration_ms", 0);
	if (t->duration_ms <= 0)
		t->duration_ms = json_int2(item, "previewDurationMs", "preview_duration_ms", 0);
	t->available = json_bool(item, "available", 1);
	t->liked = json_bool(item, "liked", 0);
	t->explicit_content = json_bool(item, "explicit", 0);
	if (!t->explicit_content) {
		char cw[32] = { 0 };
		json_str2(item, "contentWarning", "content_warning", cw, sizeof cw);
		if (ascii_ieq(cw, "explicit"))
			t->explicit_content = 1;
	}
	if (!t->explicit_content) {
		const cJSON *const disc = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "disclaimers");
		if (cJSON_IsArray(disc)) {
			const cJSON *d = NULL;
			cJSON_ArrayForEach(d, (cJSON *)disc) {
				if (cJSON_IsString(d) && d->valuestring && ascii_ieq(d->valuestring, "explicit")) {
					t->explicit_content = 1;
					break;
				}
			}
		}
	}
	const cJSON *const albums = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "albums");
	if (cJSON_IsArray(albums) && albums->child) {
		json_str(albums->child, "id", t->album_id, sizeof t->album_id);
		if (!t->cover_uri[0])
			json_str2(albums->child, "coverUri", "cover_uri", t->cover_uri, sizeof t->cover_uri);
		if (!t->cover_uri[0])
			json_str2(albums->child, "ogImage", "og_image", t->cover_uri, sizeof t->cover_uri);
	}
	const cJSON *const artists = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "artists");
	if (cJSON_IsArray(artists)) {
		size_t used = 0;
		const cJSON *a = NULL;
		cJSON_ArrayForEach(a, (cJSON *)artists) {
			char name[128];
			char aid[24];
			json_str(a, "name", name, sizeof name);
			json_str(a, "id", aid, sizeof aid);
			if (!name[0])
				continue;
			if (used + 1 < sizeof t->artist) {
				const int n = snprintf(t->artist + used, sizeof t->artist - used, "%s%s", used ? ", " : "", name);
				if (n > 0)
					used += (size_t)n < sizeof t->artist - used ? (size_t)n : (sizeof t->artist - used - 1);
			}
			if (aid[0] && t->artist_count < YM_MAX_TRACK_ARTISTS) {
				int dup = 0;
				for (int k = 0; k < t->artist_count; k++)
					if (strcmp(t->artists[k].id, aid) == 0)
						dup = 1;
				if (!dup) {
					snprintf(t->artists[t->artist_count].id, sizeof t->artists[0].id, "%s", aid);
					snprintf(t->artists[t->artist_count].name, sizeof t->artists[0].name, "%.*s",
						(int)(sizeof t->artists[0].name - 1), name);
					t->artist_count++;
				}
			}
		}
	}
	return 0;
}

static const cJSON *json_get2(const cJSON *obj, const char *key_a, const char *key_b)
{
	if (!obj)
		return NULL;
	const cJSON *const a = cJSON_GetObjectItemCaseSensitive((cJSON *)obj, key_a);
	return a ? a : cJSON_GetObjectItemCaseSensitive((cJSON *)obj, key_b);
}

static int artist_fill(const cJSON *item, YmArtist *out)
{
	memset(out, 0, sizeof *out);
	if (!cJSON_IsObject(item))
		return -1;
	json_str(item, "id", out->id, sizeof out->id);
	json_str(item, "name", out->name, sizeof out->name);
	if (!out->id[0] || !out->name[0])
		return -1;

	const cJSON *const cover = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "cover");
	if (cJSON_IsObject(cover)) {
		json_str(cover, "uri", out->cover_uri, sizeof out->cover_uri);
		if (!out->cover_uri[0]) {
			const cJSON *const items_uri = json_get2(cover, "itemsUri", "items_uri");
			if (cJSON_IsArray(items_uri) && items_uri->child && cJSON_IsString(items_uri->child) &&
				items_uri->child->valuestring)
				snprintf(out->cover_uri, sizeof out->cover_uri, "%s", items_uri->child->valuestring);
		}
	}
	if (!out->cover_uri[0])
		json_str2(item, "ogImage", "og_image", out->cover_uri, sizeof out->cover_uri);
	if (!out->cover_uri[0])
		json_str2(item, "opImage", "op_image", out->cover_uri, sizeof out->cover_uri);

	const cJSON *const genres = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "genres");
	if (cJSON_IsArray(genres)) {
		size_t used = 0;
		int gcnt = 0;
		const cJSON *g = NULL;
		cJSON_ArrayForEach(g, (cJSON *)genres) {
			if (!cJSON_IsString(g) || !g->valuestring || !g->valuestring[0])
				continue;
			if (gcnt >= 3 || used + 1 >= sizeof out->genres)
				break;
			const int n = snprintf(out->genres + used, sizeof out->genres - used, "%s%s", used ? ", " : "",
				g->valuestring);
			if (n > 0)
				used += (size_t)n < sizeof out->genres - used ? (size_t)n : (sizeof out->genres - used - 1);
			gcnt++;
		}
	}

	const cJSON *const counts = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "counts");
	if (cJSON_IsObject(counts)) {
		out->track_count = json_int(counts, "tracks", 0);
		out->album_count = json_int2(counts, "directAlbums", "direct_albums", 0);
	}
	out->likes_count = json_int2(item, "likesCount", "likes_count", 0);
	return 0;
}

static int album_fill(const cJSON *item, YmAlbum *out)
{
	memset(out, 0, sizeof *out);
	if (!cJSON_IsObject(item))
		return -1;
	json_str(item, "id", out->id, sizeof out->id);
	json_str(item, "title", out->title, sizeof out->title);
	if (!out->id[0] || !out->title[0])
		return -1;
	json_str2(item, "coverUri", "cover_uri", out->cover_uri, sizeof out->cover_uri);
	if (!out->cover_uri[0])
		json_str2(item, "ogImage", "og_image", out->cover_uri, sizeof out->cover_uri);
	json_str(item, "genre", out->genre, sizeof out->genre);
	json_str(item, "type", out->type, sizeof out->type);
	out->year = json_int(item, "year", 0);
	out->track_count = json_int2(item, "trackCount", "track_count", 0);

	const cJSON *const artists = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "artists");
	if (cJSON_IsArray(artists)) {
		size_t used = 0;
		const cJSON *a = NULL;
		cJSON_ArrayForEach(a, (cJSON *)artists) {
			char name[128];
			json_str(a, "name", name, sizeof name);
			if (!name[0] || used + 1 >= sizeof out->artist)
				continue;
			const int n = snprintf(out->artist + used, sizeof out->artist - used, "%s%s", used ? ", " : "", name);
			if (n > 0)
				used += (size_t)n < sizeof out->artist - used ? (size_t)n : (sizeof out->artist - used - 1);
		}
	}
	return 0;
}

static int track_list_has(const YmTrackList *list, const char *id)
{
	for (int i = 0; i < list->count; i++)
		if (strcmp(list->items[i].id, id) == 0)
			return 1;
	return 0;
}

static void append_tracks_array(const cJSON *arr, YmTrackList *out)
{
	if (!cJSON_IsArray(arr))
		return;
	const cJSON *item = NULL;
	cJSON_ArrayForEach(item, (cJSON *)arr) {
		if (out->count >= YM_MAX_TRACKS)
			break;
		const cJSON *inner = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "track");
		const cJSON *src = cJSON_IsObject(inner) ? inner : item;
		if (track_fill(src, &out->items[out->count]) == 0 && !track_list_has(out, out->items[out->count].id))
			out->count++;
	}
}

static void append_albums_array(const cJSON *arr, YmAlbum *out, int *count, int cap)
{
	if (!cJSON_IsArray(arr))
		return;
	const cJSON *item = NULL;
	cJSON_ArrayForEach(item, (cJSON *)arr) {
		if (*count >= cap)
			break;
		if (album_fill(item, &out[*count]) != 0)
			continue;
		int dup = 0;
		for (int k = 0; k < *count; k++)
			if (strcmp(out[k].id, out[*count].id) == 0)
				dup = 1;
		if (!dup)
			(*count)++;
	}
}

int ym_search_artists(const char *token, const char *query, YmArtistList *out, char *err, size_t err_cap)
{
	out->count = 0;
	char encoded[384];
	char url[512];
	url_encode(query, encoded, sizeof encoded);
	snprintf(url, sizeof url, "%s/search?text=%s&nocorrect=false&type=artist&page=0", API_BASE, encoded);

	YmBuffer body = { 0 };
	if (ym_http_get(url, token, &body) != 0 || body.http_code != 200) {
		set_err(err, err_cap, "search-artist", &body);
		ym_buffer_free(&body);
		return -1;
	}
	cJSON *const root = parse_body(&body, err, err_cap, "search-artist");
	ym_buffer_free(&body);
	if (!root)
		return -1;

	const cJSON *const payload = payload_of(root);
	const cJSON *const best = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "best");
	if (cJSON_IsObject(best)) {
		char btype[32];
		json_str(best, "type", btype, sizeof btype);
		const cJSON *const bres = cJSON_GetObjectItemCaseSensitive((cJSON *)best, "result");
		if (strcmp(btype, "artist") == 0 && out->count < YM_MAX_ARTISTS &&
			artist_fill(bres, &out->items[out->count]) == 0)
			out->count++;
	}
	const cJSON *const artists = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "artists");
	const cJSON *items = artists ? cJSON_GetObjectItemCaseSensitive((cJSON *)artists, "results") : NULL;
	if (!cJSON_IsArray(items) && artists)
		items = cJSON_GetObjectItemCaseSensitive((cJSON *)artists, "items");
	if (cJSON_IsArray(items)) {
		const cJSON *item = NULL;
		cJSON_ArrayForEach(item, (cJSON *)items) {
			if (out->count >= YM_MAX_ARTISTS)
				break;
			if (artist_fill(item, &out->items[out->count]) != 0)
				continue;
			int dup = 0;
			for (int k = 0; k < out->count; k++)
				if (strcmp(out->items[k].id, out->items[out->count].id) == 0)
					dup = 1;
			if (!dup)
				out->count++;
		}
	}
	cJSON_Delete(root);
	return 0;
}

int ym_artist_brief(const char *token, const char *artist_id, YmArtistBrief *out, char *err, size_t err_cap)
{
	memset(out, 0, sizeof *out);
	if (!artist_id || !artist_id[0]) {
		if (err && err_cap)
			snprintf(err, err_cap, "artist: empty id");
		return -1;
	}
	char enc_id[96];
	char url[256];
	url_encode(artist_id, enc_id, sizeof enc_id);
	snprintf(url, sizeof url, "%s/artists/%s/brief-info", API_BASE, enc_id);

	YmBuffer body = { 0 };
	if (ym_http_get(url, token, &body) != 0 || body.http_code != 200) {
		set_err(err, err_cap, "artist", &body);
		ym_buffer_free(&body);
		return -1;
	}
	cJSON *const root = parse_body(&body, err, err_cap, "artist");
	ym_buffer_free(&body);
	if (!root)
		return -1;

	const cJSON *const payload = payload_of(root);
	const cJSON *const artist_obj = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "artist");
	if (artist_fill(artist_obj, &out->artist) != 0) {
		snprintf(out->artist.id, sizeof out->artist.id, "%s", artist_id);
		if (cJSON_IsObject(artist_obj))
			json_str(artist_obj, "name", out->artist.name, sizeof out->artist.name);
	}
	if (!out->artist.cover_uri[0]) {
		const cJSON *const all_covers = json_get2(payload, "allCovers", "all_covers");
		if (cJSON_IsArray(all_covers) && all_covers->child)
			json_str(all_covers->child, "uri", out->artist.cover_uri, sizeof out->artist.cover_uri);
	}
	const cJSON *const stats = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "stats");
	if (cJSON_IsObject(stats))
		out->artist.listeners = json_int2(stats, "lastMonthListeners", "last_month_listeners", 0);

	append_albums_array(json_get2(payload, "lastReleases", "last_releases"), out->albums, &out->album_count,
		YM_MAX_ALBUMS);
	append_albums_array(cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "albums"), out->albums, &out->album_count,
		YM_MAX_ALBUMS);
	append_tracks_array(json_get2(payload, "popularTracks", "popular_tracks"), &out->tracks);
	cJSON_Delete(root);

	// Best-effort second fetch to extend past the ~10 popular tracks in brief-info.
	if (out->tracks.count < 50) {
		snprintf(url, sizeof url, "%s/artists/%s/tracks?page=0&page-size=50", API_BASE, enc_id);
		YmBuffer tb = { 0 };
		if (ym_http_get(url, token, &tb) == 0 && tb.http_code == 200 && tb.data) {
			cJSON *const troot = cJSON_ParseWithLength((const char *)tb.data, tb.len);
			if (troot) {
				const cJSON *const tp = payload_of(troot);
				append_tracks_array(cJSON_GetObjectItemCaseSensitive((cJSON *)tp, "tracks"), &out->tracks);
				cJSON_Delete(troot);
			}
		}
		ym_buffer_free(&tb);
	}
	return 0;
}

int ym_album_with_tracks(const char *token, const char *album_id, YmAlbum *meta_out, YmTrackList *tracks_out,
	char *err, size_t err_cap)
{
	if (meta_out)
		memset(meta_out, 0, sizeof *meta_out);
	if (tracks_out)
		tracks_out->count = 0;
	if (!album_id || !album_id[0]) {
		if (err && err_cap)
			snprintf(err, err_cap, "album: empty id");
		return -1;
	}
	char enc_id[96];
	char url[256];
	url_encode(album_id, enc_id, sizeof enc_id);
	snprintf(url, sizeof url, "%s/albums/%s/with-tracks", API_BASE, enc_id);

	YmBuffer body = { 0 };
	if (ym_http_get(url, token, &body) != 0 || body.http_code != 200) {
		set_err(err, err_cap, "album", &body);
		ym_buffer_free(&body);
		return -1;
	}
	cJSON *const root = parse_body(&body, err, err_cap, "album");
	ym_buffer_free(&body);
	if (!root)
		return -1;

	const cJSON *const payload = payload_of(root);
	if (meta_out)
		album_fill(payload, meta_out);
	if (tracks_out) {
		const cJSON *const volumes = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "volumes");
		if (cJSON_IsArray(volumes)) {
			const cJSON *vol = NULL;
			cJSON_ArrayForEach(vol, (cJSON *)volumes) {
				const int before = tracks_out->count;
				append_tracks_array(vol, tracks_out);
				for (int i = before; i < tracks_out->count; i++) {
					if (meta_out && !tracks_out->items[i].album_id[0])
						snprintf(tracks_out->items[i].album_id, sizeof tracks_out->items[i].album_id, "%s",
							meta_out->id);
					if (meta_out && !tracks_out->items[i].cover_uri[0] && meta_out->cover_uri[0])
						snprintf(tracks_out->items[i].cover_uri, sizeof tracks_out->items[i].cover_uri, "%s",
							meta_out->cover_uri);
				}
			}
		}
	}
	cJSON_Delete(root);
	return 0;
}

int ym_search_tracks(const char *token, const char *query, YmTrackList *out, char *err, size_t err_cap)
{
	out->count = 0;
	char encoded[384];
	char url[512];
	url_encode(query, encoded, sizeof encoded);
	snprintf(url, sizeof url, "%s/search?text=%s&nocorrect=false&type=track&page=0&playlist-in-best=true",
		API_BASE, encoded);

	YmBuffer body = { 0 };
	if (ym_http_get(url, token, &body) != 0 || body.http_code != 200) {
		set_err(err, err_cap, "search", &body);
		ym_buffer_free(&body);
		return -1;
	}
	cJSON *const root = parse_body(&body, err, err_cap, "search");
	if (!root) {
		ym_buffer_free(&body);
		return -1;
	}
	const cJSON *const payload = payload_of(root);
	const cJSON *const tracks = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "tracks");
	// Yandex search responses vary between SearchResult.items and SearchResult.results across backends.
	const cJSON *items = tracks ? cJSON_GetObjectItemCaseSensitive((cJSON *)tracks, "items") : NULL;
	if (!cJSON_IsArray(items) && tracks)
		items = cJSON_GetObjectItemCaseSensitive((cJSON *)tracks, "results");
	if (!cJSON_IsArray(items)) {
		// A wrapped search with no hits still answers 200; a flat answer without tracks is a refusal.
		if (payload != root) {
			cJSON_Delete(root);
			ym_buffer_free(&body);
			return 0;
		}
		if (err && err_cap) {
			const int shown = body.len < 200 ? (int)body.len : 200;
			snprintf(err, err_cap, "search: no tracks, answer: %.*s", shown,
				body.data ? (const char *)body.data : "");
		}
		cJSON_Delete(root);
		ym_buffer_free(&body);
		return -1;
	}

	const cJSON *item = NULL;
	cJSON_ArrayForEach(item, (cJSON *)items) {
		if (out->count >= YM_MAX_TRACKS)
			break;
		if (track_fill(item, &out->items[out->count]) == 0)
			out->count++;
	}
	xsdk_log_write("ym360: search parsed %d/%d tracks from %s", out->count, cJSON_GetArraySize(items),
		cJSON_GetObjectItemCaseSensitive((cJSON *)tracks, "items") == items ? "items" : "results");
	ym_buffer_free(&body);
	cJSON_Delete(root);
	return 0;
}

int ym_charts(const char *token, YmTrackList *out, char *err, size_t err_cap)
{
	out->count = 0;
	char url[160];
	snprintf(url, sizeof url, "%s/landing3/chart", API_BASE);

	YmBuffer body = { 0 };
	if (ym_http_get(url, token, &body) != 0 || body.http_code != 200) {
		set_err(err, err_cap, "чарт", &body);
		ym_buffer_free(&body);
		return -1;
	}
	cJSON *const root = parse_body(&body, err, err_cap, "чарт");
	if (!root) {
		ym_buffer_free(&body);
		return -1;
	}
	const cJSON *const payload = payload_of(root);
	const cJSON *const chart = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "chart");
	const cJSON *const tracks = chart ? cJSON_GetObjectItemCaseSensitive((cJSON *)chart, "tracks") : NULL;
	if (!cJSON_IsArray(tracks)) {
		if (err && err_cap) {
			const int shown = body.len < 200 ? (int)body.len : 200;
			snprintf(err, err_cap, "чарт: нет треков, ответ: %.*s", shown,
				body.data ? (const char *)body.data : "");
		}
		ym_buffer_free(&body);
		cJSON_Delete(root);
		return -1;
	}
	// Chart rows are TrackShort: id, chart position and the full track under "track".
	const cJSON *item = NULL;
	cJSON_ArrayForEach(item, (cJSON *)tracks) {
		if (out->count >= YM_MAX_TRACKS)
			break;
		const cJSON *const track = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "track");
		const cJSON *const use = cJSON_IsObject(track) ? track : item;
		if (track_fill(use, &out->items[out->count]) == 0)
			out->count++;
	}
	if (out->count > 0)
		xsdk_log_write("ym360: chart sample dur=%d cover=%d uri='%.60s'", out->items[0].duration_ms,
			out->items[0].cover_uri[0] != '\0', out->items[0].cover_uri);
	ym_buffer_free(&body);
	cJSON_Delete(root);
	return 0;
}

static const char YM_CLIENT_HDR[] = "X-Yandex-Music-Client: YandexMusicAndroid/24023621";
static const char WAVE_FROM_SESSION[] = "radio-mobile-user-onyourwave-default";
static const char WAVE_FROM_STATION[] = "mobile-radio-user-onyourwave";

static int json_is_true2(const cJSON *obj, const char *ka, const char *kb)
{
	const cJSON *const v = json_get2(obj, ka, kb);
	return v != NULL && cJSON_IsTrue(v);
}

static void format_track_key(const char *track_id, const char *album_id, char *out, size_t cap)
{
	if (!track_id || !track_id[0]) {
		out[0] = '\0';
		return;
	}
	if (album_id && album_id[0])
		snprintf(out, cap, "%s:%s", track_id, album_id);
	else
		snprintf(out, cap, "%s", track_id);
}

static void wave_fill_sequence(const cJSON *sequence, const char *batch_id, YmTrackList *out)
{
	out->count = 0;
	const cJSON *item = NULL;
	cJSON_ArrayForEach(item, (cJSON *)sequence) {
		if (out->count >= YM_MAX_TRACKS)
			break;
		const cJSON *const track = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "track");
		if (!cJSON_IsObject(track))
			continue;
		YmTrack *const dst = &out->items[out->count];
		if (track_fill(track, dst) == 0) {
			if (batch_id && batch_id[0])
				snprintf(dst->wave_batch_id, sizeof dst->wave_batch_id, "%s", batch_id);
			out->count++;
		}
	}
}

static void append_recent_queue_json(cJSON *root, const char recent_ids[][48], int recent_count)
{
	cJSON *const q = cJSON_CreateArray();
	if (!q)
		return;
	for (int i = 0; i < recent_count; i++) {
		if (recent_ids[i][0])
			cJSON_AddItemToArray(q, cJSON_CreateString(recent_ids[i]));
	}
	cJSON_AddItemToObject(root, "queue", q);
}

static int wave_session_call(const char *token, int is_new, YmWaveCtx *ctx, const char recent_ids[][48],
	int recent_count, YmTrackList *out, YmProgress *progress, int *need_new_out, int *http_out, char *err_sample,
	size_t err_sample_cap)
{
	*need_new_out = 0;
	*http_out = 0;
	if (err_sample && err_sample_cap)
		err_sample[0] = '\0';

	cJSON *const req = cJSON_CreateObject();
	if (!req)
		return -1;
	if (is_new) {
		cJSON *const seeds = cJSON_CreateArray();
		cJSON_AddItemToArray(seeds, cJSON_CreateString("user:onyourwave"));
		cJSON_AddItemToObject(req, "seeds", seeds);
		cJSON_AddBoolToObject(req, "includeTracksInResponse", 1);
		cJSON_AddBoolToObject(req, "interactive", 1);
		if (recent_count > 0)
			append_recent_queue_json(req, recent_ids, recent_count);
	} else {
		append_recent_queue_json(req, recent_ids, recent_count);
	}
	char *const json = cJSON_PrintUnformatted(req);
	cJSON_Delete(req);
	if (!json)
		return -1;

	char url[420];
	if (is_new) {
		snprintf(url, sizeof url, "%s/rotor/session/new", API_BASE);
	} else {
		char enc_sid[260] = { 0 };
		url_encode(ctx->session_id, enc_sid, sizeof enc_sid);
		snprintf(url, sizeof url, "%s/rotor/session/%s/tracks", API_BASE, enc_sid);
	}

	YmBuffer body = { 0 };
	const int hrc = ym_http_post_json_ex(url, json, token, YM_CLIENT_HDR, &body, progress, 15);
	cJSON_free(json);
	*http_out = body.http_code;
	if (hrc != 0 || body.http_code != 200) {
		if (err_sample && err_sample_cap) {
			if (body.data && body.len > 0)
				snprintf(err_sample, err_sample_cap, "%.*s", (int)(body.len < 120 ? body.len : 120),
					(const char *)body.data);
			else
				snprintf(err_sample, err_sample_cap, "%.*s", (int)(err_sample_cap - 1), body.error);
		}
		ym_buffer_free(&body);
		return -1;
	}

	cJSON *const root = cJSON_Parse((const char *)body.data);
	if (!root) {
		ym_buffer_free(&body);
		return -1;
	}
	const cJSON *const payload = payload_of(root);
	if (!is_new &&
		(json_is_true2(payload, "unknownSession", "unknown_session") ||
			json_is_true2(payload, "terminated", "terminated"))) {
		*need_new_out = 1;
		cJSON_Delete(root);
		ym_buffer_free(&body);
		return -1;
	}
	const cJSON *const seq = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "sequence");
	if (!cJSON_IsArray(seq)) {
		if (err_sample && err_sample_cap)
			snprintf(err_sample, err_sample_cap, "%.*s", (int)(body.len < 120 ? body.len : 120),
				body.data ? (const char *)body.data : "");
		cJSON_Delete(root);
		ym_buffer_free(&body);
		return -1;
	}
	if (is_new) {
		char sid[128] = { 0 };
		json_str2(payload, "radioSessionId", "radio_session_id", sid, sizeof sid);
		if (!sid[0]) {
			cJSON_Delete(root);
			ym_buffer_free(&body);
			return -1;
		}
		snprintf(ctx->session_id, sizeof ctx->session_id, "%s", sid);
	}
	char bid[96] = { 0 };
	json_str2(payload, "batchId", "batch_id", bid, sizeof bid);
	if (bid[0])
		snprintf(ctx->batch_id, sizeof ctx->batch_id, "%s", bid);
	ctx->use_session = 1;
	wave_fill_sequence(seq, ctx->batch_id, out);
	xsdk_log_write("ym360: wave session ok (new=%d n=%d q=%d sid=%.18s batch=%.18s)", is_new, out->count, recent_count,
		ctx->session_id, ctx->batch_id);
	cJSON_Delete(root);
	ym_buffer_free(&body);
	return 0;
}

int ym_wave_fetch(const char *token, int fresh, YmWaveCtx *ctx, const char recent_ids[][48], int recent_count,
	YmTrackList *out, YmProgress *progress, char *err, size_t err_cap)
{
	out->count = 0;
	if (!ctx)
		return -1;
	if (fresh) {
		ctx->use_session = 1;
		ctx->session_id[0] = '\0';
		ctx->batch_id[0] = '\0';
	}

	if (ctx->use_session) {
		int need_new = 0;
		int http_code = 0;
		char sample[200] = { 0 };
		const int want_new = (fresh || !ctx->session_id[0]) ? 1 : 0;
		if (wave_session_call(token, want_new, ctx, recent_ids, recent_count, out, progress, &need_new, &http_code,
				sample, sizeof sample) == 0)
			return 0;
		if (progress && progress->cancel)
			return -1;
		if (!want_new && need_new) {
			xsdk_log_write("ym360: wave session expired, creating new");
			ctx->session_id[0] = '\0';
			ctx->batch_id[0] = '\0';
			if (wave_session_call(token, 1, ctx, recent_ids, recent_count, out, progress, &need_new, &http_code,
					sample, sizeof sample) == 0)
				return 0;
			if (progress && progress->cancel)
				return -1;
		}
		xsdk_log_write("ym360: wave session failed (http=%d msg=%.110s), falling back to station", http_code, sample);
		ctx->use_session = 0;
		ctx->session_id[0] = '\0';
	}

	// Legacy fallback: /rotor/station/user:onyourwave/tracks (still records batchId for feedback).
	char url[256];
	snprintf(url, sizeof url, "%s/rotor/station/user:onyourwave/tracks?settings2=True", API_BASE);
	if (recent_count > 0 && recent_ids[recent_count - 1][0]) {
		char last_id[32] = { 0 };
		const char *const raw = recent_ids[recent_count - 1];
		const char *const colon = strchr(raw, ':');
		const size_t n = colon ? (size_t)(colon - raw) : strlen(raw);
		snprintf(last_id, sizeof last_id, "%.*s", (int)(n < sizeof last_id - 1 ? n : sizeof last_id - 1), raw);
		if (last_id[0]) {
			const size_t used = strlen(url);
			snprintf(url + used, sizeof url - used, "&queue=%s", last_id);
		}
	}

	YmBuffer body = { 0 };
	if (ym_http_download_timeout(url, token, &body, progress, 15) != 0 || body.http_code != 200) {
		set_err(err, err_cap, "волна", &body);
		ym_buffer_free(&body);
		return -1;
	}
	cJSON *const root = parse_body(&body, err, err_cap, "волна");
	if (!root) {
		ym_buffer_free(&body);
		return -1;
	}
	const cJSON *const payload = payload_of(root);
	const cJSON *const sequence = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "sequence");
	if (!cJSON_IsArray(sequence)) {
		if (err && err_cap) {
			const int shown = body.len < 200 ? (int)body.len : 200;
			snprintf(err, err_cap, "волна: нет последовательности, ответ: %.*s", shown,
				body.data ? (const char *)body.data : "");
		}
		ym_buffer_free(&body);
		cJSON_Delete(root);
		return -1;
	}
	json_str2(payload, "batchId", "batch_id", ctx->batch_id, sizeof ctx->batch_id);
	wave_fill_sequence(sequence, ctx->batch_id, out);
	xsdk_log_write("ym360: wave station ok (n=%d batch=%.18s)", out->count, ctx->batch_id);
	ym_buffer_free(&body);
	cJSON_Delete(root);
	return 0;
}

int ym_wave_feedback(const char *token, const char *session_id, const char *batch_id, YmWaveFbType type,
	const char *track_id, const char *album_id, double played_seconds, const char *timestamp_iso,
	YmProgress *progress)
{
	static const char *const names[8] = {
		"radioStarted", "trackStarted", "trackFinished", "skip", "like", "unlike", "dislike", "undislike",
	};
	const int ti = (int)type;
	if (ti < 0 || ti >= 8)
		return -1;
	const char *const tname = names[ti];
	char ts[40];
	if (timestamp_iso && timestamp_iso[0])
		snprintf(ts, sizeof ts, "%s", timestamp_iso);
	else
		ym_http_utc_iso(ts, sizeof ts);

	char tkey[56] = { 0 };
	format_track_key(track_id, album_id, tkey, sizeof tkey);
	const int has_played = (type == YM_WFB_TRACK_FINISHED || type == YM_WFB_SKIP || type == YM_WFB_DISLIKE);
	const double played_r = played_seconds > 0.0 ? (double)((int64_t)(played_seconds * 10.0 + 0.5)) / 10.0 : 0.0;
	const int use_sess = (session_id && session_id[0] != '\0');

	cJSON *const root = cJSON_CreateObject();
	if (!root)
		return -1;
	if (use_sess) {
		cJSON *const ev = cJSON_CreateObject();
		cJSON_AddStringToObject(ev, "type", tname);
		cJSON_AddStringToObject(ev, "timestamp", ts);
		if (type != YM_WFB_RADIO_STARTED && tkey[0])
			cJSON_AddStringToObject(ev, "trackId", tkey);
		if (has_played)
			cJSON_AddNumberToObject(ev, "totalPlayedSeconds", played_r);
		cJSON_AddItemToObject(root, "event", ev);
		if (batch_id && batch_id[0])
			cJSON_AddStringToObject(root, "batchId", batch_id);
		cJSON_AddStringToObject(root, "from", WAVE_FROM_SESSION);
	} else {
		cJSON_AddStringToObject(root, "type", tname);
		cJSON_AddStringToObject(root, "timestamp", ts);
		if (type != YM_WFB_RADIO_STARTED && tkey[0])
			cJSON_AddStringToObject(root, "trackId", tkey);
		if (type == YM_WFB_RADIO_STARTED)
			cJSON_AddStringToObject(root, "from", WAVE_FROM_STATION);
		if (has_played && played_r > 0.0)
			cJSON_AddNumberToObject(root, "totalPlayedSeconds", played_r);
	}
	char *const json = cJSON_PrintUnformatted(root);
	cJSON_Delete(root);
	if (!json)
		return -1;

	char url[460];
	if (use_sess) {
		char enc_sid[260] = { 0 };
		url_encode(session_id, enc_sid, sizeof enc_sid);
		snprintf(url, sizeof url, "%s/rotor/session/%s/feedback", API_BASE, enc_sid);
	} else if (batch_id && batch_id[0]) {
		char enc_bid[220] = { 0 };
		url_encode(batch_id, enc_bid, sizeof enc_bid);
		snprintf(url, sizeof url, "%s/rotor/station/user:onyourwave/feedback?batch-id=%s", API_BASE, enc_bid);
	} else {
		snprintf(url, sizeof url, "%s/rotor/station/user:onyourwave/feedback", API_BASE);
	}

	YmBuffer body = { 0 };
	const int hrc =
		ym_http_post_json_ex(url, json, token, use_sess ? YM_CLIENT_HDR : NULL, &body, progress, 6);
	cJSON_free(json);
	if (hrc != 0 || body.http_code < 200 || body.http_code >= 300) {
		if (!progress || !progress->cancel)
			xsdk_log_write("ym360: wave fb %s fail (sess=%d http=%d body=%.*s)", tname, use_sess, body.http_code,
				(int)(body.len < 100 ? body.len : 100), body.data ? (const char *)body.data : body.error);
		ym_buffer_free(&body);
		return -1;
	}
	xsdk_log_write("ym360: wave fb %s ok (sess=%d track=%s played=%.1f)", tname, use_sess, tkey, played_r);
	ym_buffer_free(&body);
	return 0;
}

static void md5_hex(const char *input, char out[MD5_BYTES * 2 + 1])
{
	unsigned char digest[MD5_BYTES];
	mbedtls_md5_context ctx;
	mbedtls_md5_init(&ctx);
	mbedtls_md5_starts(&ctx);
	mbedtls_md5_update(&ctx, (const unsigned char *)input, strlen(input));
	mbedtls_md5_finish(&ctx, digest);
	mbedtls_md5_free(&ctx);
	for (int i = 0; i < MD5_BYTES; i++)
		snprintf(out + i * 2, 3, "%02x", digest[i]);
	out[MD5_BYTES * 2] = '\0';
}

int ym_track_mp3_url(const char *token, const char *track_id, const char *album_id, char *url_out, size_t url_cap,
	int *preview, char *err, size_t err_cap)
{
	*preview = 0;
	char url[320];
	snprintf(url, sizeof url, "%s/tracks/%s/download-info?album=%s&codec=mp3", API_BASE, track_id,
		album_id[0] ? album_id : "0");

	YmBuffer body = { 0 };
	if (ym_http_get(url, token, &body) != 0 || body.http_code != 200) {
		set_err(err, err_cap, "download-info", &body);
		ym_buffer_free(&body);
		return -1;
	}
	cJSON *const root = parse_body(&body, err, err_cap, "download-info");
	ym_buffer_free(&body);
	if (!root)
		return -1;

	cJSON *list = root;
	if (!cJSON_IsArray(list)) {
		const cJSON *const result = cJSON_GetObjectItemCaseSensitive(root, "result");
		list = (cJSON *)result;
	}
	char info_url[512] = { 0 };
	int best_bitrate = -1;
	int best_preview = 0;
	if (cJSON_IsArray(list)) {
		const cJSON *item = NULL;
		cJSON_ArrayForEach(item, list) {
			char codec[16] = { 0 };
			json_str(item, "codec", codec, sizeof codec);
			if (strcmp(codec, "mp3") != 0)
				continue;
			const int bitrate = json_int2(item, "bitrateInKbps", "bitrate_in_kbps", 0);
			const int is_preview = json_bool(item, "preview", 0);
			// A full track beats any preview, then the highest bitrate wins.
			const int better = (is_preview == best_preview) ? bitrate > best_bitrate
														   : (!is_preview && best_preview);
			if (better || !info_url[0]) {
				if (!info_url[0] || better) {
					json_str2(item, "downloadInfoUrl", "download_info_url", info_url, sizeof info_url);
					best_bitrate = bitrate;
					best_preview = is_preview;
				}
			}
		}
	}
	cJSON_Delete(root);
	if (!info_url[0]) {
		if (err && err_cap)
			snprintf(err, err_cap, "download-info: no mp3 option");
		return -1;
	}
	*preview = best_preview;

	// Yandex still serves XML by default, but the signed field can be omitted there on current backends.
	// format=json returns the same host/path/ts/s tuple without brittle XML parsing.
	char json_url[640];
	const char *const sep = strchr(info_url, '?') ? "&" : "?";
	if (snprintf(json_url, sizeof json_url, "%s%sformat=json", info_url, sep) >= (int)sizeof json_url) {
		if (err && err_cap)
			snprintf(err, err_cap, "download-info URL too long");
		return -1;
	}
	if (ym_http_get(json_url, token, &body) != 0 || body.http_code != 200 || !body.data) {
		set_err(err, err_cap, "download-info json", &body);
		ym_buffer_free(&body);
		return -1;
	}
	cJSON *const json_root = parse_body(&body, err, err_cap, "download-info json");
	ym_buffer_free(&body);
	if (!json_root)
		return -1;
	const cJSON *const data = payload_of(json_root);
	char host[128] = { 0 };
	char path[320] = { 0 };
	char ts[32] = { 0 };
	char s[96] = { 0 };
	json_str(data, "host", host, sizeof host);
	json_str(data, "path", path, sizeof path);
	json_str(data, "ts", ts, sizeof ts);
	json_str(data, "s", s, sizeof s);
	// Some answers provide a preferred regional host list.
	const cJSON *const regions = cJSON_GetObjectItemCaseSensitive((cJSON *)data, "regional-hosts");
	if (cJSON_IsArray(regions) && cJSON_IsString(regions->child) && regions->child->valuestring)
		snprintf(host, sizeof host, "%s", regions->child->valuestring);
	if (!host[0] || !path[0] || !ts[0] || !s[0]) {
		xsdk_log_write("ym360: download-info json fields host=%d path=%d ts=%d s=%d",
			host[0] != '\0', path[0] != '\0', ts[0] != '\0', s[0] != '\0');
		if (err && err_cap)
			snprintf(err, err_cap, "download-info: missing signed URL fields");
		cJSON_Delete(json_root);
		return -1;
	}
	cJSON_Delete(json_root);
	if (path[0] == '/')
		memmove(path, path + 1, strlen(path)); // signature excludes the leading slash

	char signed_part[MD5_BYTES * 2 + 1];
	char to_hash[512];
	snprintf(to_hash, sizeof to_hash, "%s%s%s", SIGN_SALT, path, s);
	md5_hex(to_hash, signed_part);
	if (snprintf(url_out, url_cap, "https://%s/get-mp3/%s/%s/%s", host, signed_part, ts, path) >= (int)url_cap) {
		if (err && err_cap)
			snprintf(err, err_cap, "direct url too long");
		return -1;
	}
	return 0;
}

static int resolve_uid(const char *token, char *uid_out, size_t uid_cap, char *err, size_t err_cap)
{
	// Worker-thread-only cache keyed on the current OAuth token to avoid hitting /account/status repeatedly.
	static char cached_token[512];
	static char cached_uid[32];
	if (cached_uid[0] && token && strcmp(cached_token, token) == 0) {
		snprintf(uid_out, uid_cap, "%s", cached_uid);
		return 0;
	}
	YmBuffer body = { 0 };
	if (ym_http_get("https://api.music.yandex.net/account/status", token, &body) != 0 || body.http_code != 200) {
		set_err(err, err_cap, "account/status", &body);
		ym_buffer_free(&body);
		return -1;
	}
	cJSON *const root = parse_body(&body, err, err_cap, "account/status");
	ym_buffer_free(&body);
	if (!root)
		return -1;
	const cJSON *const payload = payload_of(root);
	const cJSON *const account = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "account");
	char uid[32] = { 0 };
	if (cJSON_IsObject(account))
		json_str(account, "uid", uid, sizeof uid);
	if (!uid[0])
		json_str(payload, "uid", uid, sizeof uid);
	cJSON_Delete(root);
	if (!uid[0]) {
		if (err && err_cap)
			snprintf(err, err_cap, "account/status: missing uid");
		return -1;
	}
	snprintf(cached_token, sizeof cached_token, "%s", token ? token : "");
	snprintf(cached_uid, sizeof cached_uid, "%s", uid);
	snprintf(uid_out, uid_cap, "%s", uid);
	return 0;
}

typedef struct {
	char id[24];
	char album_id[24];
} LikedRef;

static int fetch_tracks_batch_ex(const char *token, const LikedRef *refs, int n, int mark_liked,
	YmProgress *progress, YmTrackList *out, char *err, size_t err_cap)
{
	if (n <= 0)
		return 0;
	const size_t cap = 32u + (size_t)n * 68u;
	char *const form = malloc(cap);
	if (!form) {
		if (err && err_cap)
			snprintf(err, err_cap, "треки: нехватка памяти");
		return -1;
	}
	size_t used = (size_t)snprintf(form, cap, "with-positions=false");
	for (int i = 0; i < n; i++) {
		int wrote = 0;
		if (refs[i].album_id[0])
			wrote = snprintf(form + used, cap - used, "&track-ids=%s%%3A%s", refs[i].id, refs[i].album_id);
		else
			wrote = snprintf(form + used, cap - used, "&track-ids=%s", refs[i].id);
		if (wrote < 0 || (size_t)wrote >= cap - used)
			break;
		used += (size_t)wrote;
	}
	char url[96];
	snprintf(url, sizeof url, "%s/tracks", API_BASE);
	YmBuffer body = { 0 };
	const int http_rc = progress ? ym_http_post_form_ex(url, form, token, &body, progress, 25)
								 : ym_http_post_form_auth(url, form, token, &body);
	free(form);
	if (http_rc != 0 || body.http_code != 200) {
		set_err(err, err_cap, "треки", &body);
		ym_buffer_free(&body);
		return -1;
	}
	cJSON *const root = parse_body(&body, err, err_cap, "треки");
	ym_buffer_free(&body);
	if (!root)
		return -1;
	const cJSON *arr = cJSON_IsArray(root) ? root : cJSON_GetObjectItemCaseSensitive(root, "result");
	if (!cJSON_IsArray(arr)) {
		if (err && err_cap)
			snprintf(err, err_cap, "треки: неожиданный формат /tracks");
		cJSON_Delete(root);
		return -1;
	}
	const cJSON *item = NULL;
	cJSON_ArrayForEach(item, (cJSON *)arr) {
		if (out->count >= YM_MAX_TRACKS)
			break;
		YmTrack *const dst = &out->items[out->count];
		if (track_fill(item, dst) == 0 && dst->title[0]) {
			if (mark_liked)
				dst->liked = 1;
			out->count++;
		}
	}
	cJSON_Delete(root);
	return 0;
}

static int fetch_tracks_batch(
	const char *token, const LikedRef *refs, int n, YmTrackList *out, char *err, size_t err_cap)
{
	return fetch_tracks_batch_ex(token, refs, n, 1, NULL, out, err, err_cap);
}

int ym_likes_tracks(
	const char *token, YmTrackList *out, YmLikedIds *ids_out, int *total_out, char *err, size_t err_cap)
{
	if (out)
		out->count = 0;
	if (total_out)
		*total_out = 0;
	char uid[32] = { 0 };
	if (resolve_uid(token, uid, sizeof uid, err, err_cap) != 0)
		return -1;

	char url[192];
	snprintf(url, sizeof url, "%s/users/%s/likes/tracks", API_BASE, uid);
	YmBuffer body = { 0 };
	if (ym_http_get(url, token, &body) != 0 || body.http_code != 200) {
		set_err(err, err_cap, "избранное", &body);
		ym_buffer_free(&body);
		return -1;
	}
	cJSON *const root = parse_body(&body, err, err_cap, "избранное");
	if (!root) {
		ym_buffer_free(&body);
		return -1;
	}
	const cJSON *const payload = payload_of(root);
	const cJSON *const lib = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "library");
	const cJSON *const tracks = cJSON_IsObject(lib) ? cJSON_GetObjectItemCaseSensitive((cJSON *)lib, "tracks")
													: cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "tracks");
	if (!cJSON_IsArray(tracks)) {
		if (err && err_cap) {
			const int shown = body.len < 200 ? (int)body.len : 200;
			snprintf(err, err_cap, "избранное: нет треков, ответ: %.*s", shown,
				body.data ? (const char *)body.data : "");
		}
		ym_buffer_free(&body);
		cJSON_Delete(root);
		return -1;
	}
	ym_buffer_free(&body);

	const int total = cJSON_GetArraySize(tracks);
	if (total_out)
		*total_out = total;
	if (ids_out) {
		ids_out->count = 0;
		ids_out->total = total;
		ids_out->valid = 1;
	}

	LikedRef *refs = NULL;
	int ref_count = 0;
	if (out && total > 0) {
		const int want = total < YM_MAX_TRACKS ? total : YM_MAX_TRACKS;
		refs = calloc((size_t)want, sizeof *refs);
		if (!refs) {
			cJSON_Delete(root);
			if (err && err_cap)
				snprintf(err, err_cap, "избранное: нехватка памяти");
			return -1;
		}
	}

	const cJSON *item = NULL;
	cJSON_ArrayForEach(item, (cJSON *)tracks) {
		char tid[24] = { 0 };
		json_str(item, "id", tid, sizeof tid);
		if (!tid[0])
			continue;
		if (ids_out && ids_out->count < YM_MAX_LIKED_IDS)
			snprintf(ids_out->ids[ids_out->count++], sizeof ids_out->ids[0], "%s", tid);
		if (refs && ref_count < YM_MAX_TRACKS) {
			snprintf(refs[ref_count].id, sizeof refs[ref_count].id, "%s", tid);
			json_str2(item, "albumId", "album_id", refs[ref_count].album_id, sizeof refs[ref_count].album_id);
			ref_count++;
		}
	}
	cJSON_Delete(root);

	int rc = 0;
	if (refs) {
		for (int off = 0; off < ref_count; off += 50) {
			const int chunk = ref_count - off < 50 ? ref_count - off : 50;
			if (fetch_tracks_batch(token, refs + off, chunk, out, err, err_cap) != 0) {
				rc = out->count > 0 ? 0 : -1;
				break;
			}
		}
		free(refs);
	}
	xsdk_log_write("ym360: likes loaded %d/%d tracks", out ? out->count : 0, total);
	return rc;
}

int ym_likes_artists(
	const char *token, YmArtistList *out, YmLikedIds *ids_out, int *total_out, char *err, size_t err_cap)
{
	if (out)
		out->count = 0;
	if (total_out)
		*total_out = 0;
	char uid[32] = { 0 };
	if (resolve_uid(token, uid, sizeof uid, err, err_cap) != 0)
		return -1;

	char url[224];
	snprintf(url, sizeof url, "%s/users/%s/likes/artists?with-timestamps=true", API_BASE, uid);
	YmBuffer body = { 0 };
	if (ym_http_get(url, token, &body) != 0 || body.http_code != 200) {
		set_err(err, err_cap, "любимые исполнители", &body);
		ym_buffer_free(&body);
		return -1;
	}
	cJSON *const root = parse_body(&body, err, err_cap, "любимые исполнители");
	if (!root) {
		ym_buffer_free(&body);
		return -1;
	}
	const cJSON *const res = cJSON_GetObjectItemCaseSensitive((cJSON *)root, "result");
	const cJSON *arr = cJSON_IsArray(res) ? res : (cJSON_IsArray(root) ? root : NULL);
	if (!arr) {
		const cJSON *const payload = payload_of(root);
		if (cJSON_IsObject(payload)) {
			const cJSON *const lib = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "library");
			arr = cJSON_IsObject(lib) ? cJSON_GetObjectItemCaseSensitive((cJSON *)lib, "artists")
									  : cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "artists");
		}
	}
	if (!cJSON_IsArray(arr)) {
		if (err && err_cap) {
			const int shown = body.len < 240 ? (int)body.len : 240;
			snprintf(err, err_cap, "любимые исполнители: неожиданный ответ: %.*s", shown,
				body.data ? (const char *)body.data : "");
		}
		ym_buffer_free(&body);
		cJSON_Delete(root);
		return -1;
	}

	const int total = cJSON_GetArraySize(arr);
	if (total_out)
		*total_out = total;
	if (ids_out) {
		ids_out->count = 0;
		ids_out->total = total;
		ids_out->valid = 1;
	}

	char first_ts[40] = { 0 };
	char last_ts[40] = { 0 };
	if (total > 1) {
		const cJSON *const first_el = cJSON_GetArrayItem((cJSON *)arr, 0);
		const cJSON *const last_el = cJSON_GetArrayItem((cJSON *)arr, total - 1);
		if (first_el)
			json_str(first_el, "timestamp", first_ts, sizeof first_ts);
		if (last_el)
			json_str(last_el, "timestamp", last_ts, sizeof last_ts);
	}
	const int reverse = first_ts[0] && last_ts[0] && strcmp(first_ts, last_ts) < 0;
	const int out_skip = (reverse && total > YM_MAX_ARTISTS) ? (total - YM_MAX_ARTISTS) : 0;
	int raw_idx = 0;
	const cJSON *item = NULL;
	cJSON_ArrayForEach(item, (cJSON *)arr) {
		const int idx_now = raw_idx++;
		const cJSON *aobj = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "artist");
		if (!cJSON_IsObject(aobj))
			aobj = item;
		YmArtist ar;
		if (artist_fill(aobj, &ar) != 0)
			continue;
		int dup_id = 0;
		if (ids_out) {
			for (int k = 0; k < ids_out->count; k++)
				if (strcmp(ids_out->ids[k], ar.id) == 0) {
					dup_id = 1;
					break;
				}
			if (!dup_id && ids_out->count < YM_MAX_LIKED_IDS)
				snprintf(ids_out->ids[ids_out->count++], sizeof ids_out->ids[0], "%s", ar.id);
		}
		if (out && idx_now >= out_skip && out->count < YM_MAX_ARTISTS) {
			int dup = dup_id;
			for (int k = 0; !dup && k < out->count; k++)
				if (strcmp(out->items[k].id, ar.id) == 0)
					dup = 1;
			if (!dup)
				out->items[out->count++] = ar;
		}
	}
	// If the server returned liked artists oldest-first, reverse so the most recently added appear first on Home.
	if (reverse && out && out->count > 1) {
		for (int i = 0, j = out->count - 1; i < j; i++, j--) {
			const YmArtist tmp = out->items[i];
			out->items[i] = out->items[j];
			out->items[j] = tmp;
		}
	}
	cJSON_Delete(root);
	if (total > 0 && out && out->count == 0) {
		const int shown = body.len < 240 ? (int)body.len : 240;
		xsdk_log_write("ym360: liked artists parsed 0/%d, sample: %.*s", total, shown,
			body.data ? (const char *)body.data : "");
	} else {
		xsdk_log_write("ym360: liked artists loaded %d/%d", out ? out->count : 0, total);
	}
	ym_buffer_free(&body);
	return 0;
}

int ym_artist_set_liked(const char *token, const char *artist_id, int liked, char *err, size_t err_cap)
{
	if (!artist_id || !artist_id[0]) {
		if (err && err_cap)
			snprintf(err, err_cap, "исполнитель: пустой id");
		return -1;
	}
	char uid[32] = { 0 };
	if (resolve_uid(token, uid, sizeof uid, err, err_cap) != 0)
		return -1;

	YmBuffer body = { 0 };
	char url[192];
	snprintf(url, sizeof url, "%s/users/%s/likes/artists/%s", API_BASE, uid,
		liked ? "add-multiple" : "remove");
	char enc_id[72] = { 0 };
	url_encode(artist_id, enc_id, sizeof enc_id);
	char form[112];
	snprintf(form, sizeof form, "artist-ids=%s", enc_id);
	const int http_rc = ym_http_post_form_auth(url, form, token, &body);
	const int shown = body.len < 160 ? (int)body.len : 160;
	xsdk_log_write("ym360: artist_set_liked id=%s liked=%d rc=%d http=%d body=%.*s", artist_id, liked, http_rc,
		body.http_code, shown, body.data ? (const char *)body.data : "");
	if (http_rc != 0 || body.http_code < 200 || body.http_code >= 300) {
		set_err(err, err_cap, liked ? "добавление исполнителя в избранное" : "удаление исполнителя из избранного",
			&body);
		ym_buffer_free(&body);
		return -1;
	}
	if (body.data && body.len > 0) {
		cJSON *const root = cJSON_Parse((const char *)body.data);
		if (root) {
			const cJSON *const jerr = cJSON_GetObjectItemCaseSensitive(root, "error");
			const cJSON *const jres = cJSON_GetObjectItemCaseSensitive(root, "result");
			const int bad_str = cJSON_IsString(jres) && jres->valuestring && !ascii_ieq(jres->valuestring, "ok");
			const int has_err = jerr != NULL && !cJSON_IsNull(jerr);
			cJSON_Delete(root);
			if (has_err || bad_str) {
				if (err && err_cap)
					snprintf(err, err_cap, "исполнитель: сервер отклонил запрос: %.*s", shown,
						(const char *)body.data);
				ym_buffer_free(&body);
				return -1;
			}
		}
	}
	ym_buffer_free(&body);
	return 0;
}

static void clean_single_line(char *s)
{
	if (!s)
		return;
	char *dst = s;
	int prev_sp = 1;
	for (const char *src = s; *src; src++) {
		const unsigned char c = (unsigned char)*src;
		if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
			if (!prev_sp) {
				*dst++ = ' ';
				prev_sp = 1;
			}
		} else {
			*dst++ = (char)c;
			prev_sp = 0;
		}
	}
	if (dst > s && dst[-1] == ' ')
		dst--;
	*dst = '\0';
}

static void playlist_cover_from_obj(const cJSON *cov, char *out, size_t cap)
{
	if (!cJSON_IsObject(cov) || out[0])
		return;
	json_str(cov, "uri", out, cap);
	if (out[0])
		return;
	const cJSON *items = cJSON_GetObjectItemCaseSensitive((cJSON *)cov, "itemsUri");
	if (!cJSON_IsArray(items))
		items = cJSON_GetObjectItemCaseSensitive((cJSON *)cov, "items_uri");
	if (cJSON_IsArray(items)) {
		const cJSON *const first = cJSON_GetArrayItem((cJSON *)items, 0);
		if (cJSON_IsString(first) && first->valuestring && first->valuestring[0])
			snprintf(out, cap, "%s", first->valuestring);
	}
}

static int playlist_fill(const cJSON *obj, YmPlaylist *out, const char *preview_desc, const char *gen_type,
	YmPlaylistCategory category, int is_mine, int is_liked)
{
	memset(out, 0, sizeof *out);
	if (!cJSON_IsObject(obj))
		return -1;
	json_str(obj, "uid", out->uid, sizeof out->uid);
	const cJSON *const owner = cJSON_GetObjectItemCaseSensitive((cJSON *)obj, "owner");
	if (!out->uid[0] && cJSON_IsObject(owner))
		json_str(owner, "uid", out->uid, sizeof out->uid);
	json_str(obj, "kind", out->kind, sizeof out->kind);
	json_str2(obj, "playlistUuid", "playlist_uuid", out->uuid, sizeof out->uuid);
	json_str(obj, "title", out->title, sizeof out->title);
	if ((!out->uid[0] || !out->kind[0]) && !out->uuid[0])
		return -1;
	if (!out->title[0])
		return -1;
	if (out->uid[0] && out->kind[0])
		snprintf(out->key, sizeof out->key, "%s:%s", out->uid, out->kind);
	else
		snprintf(out->key, sizeof out->key, "%s", out->uuid);

	if (gen_type && gen_type[0])
		snprintf(out->gen_type, sizeof out->gen_type, "%s", gen_type);
	else
		json_str2(obj, "generatedPlaylistType", "generated_playlist_type", out->gen_type, sizeof out->gen_type);

	if (preview_desc && preview_desc[0])
		snprintf(out->subtitle, sizeof out->subtitle, "%s", preview_desc);
	else
		json_str(obj, "description", out->subtitle, sizeof out->subtitle);
	clean_single_line(out->subtitle);

	if (cJSON_IsObject(owner)) {
		json_str(owner, "name", out->owner_name, sizeof out->owner_name);
		if (!out->owner_name[0])
			json_str(owner, "login", out->owner_name, sizeof out->owner_name);
	}
	playlist_cover_from_obj(cJSON_GetObjectItemCaseSensitive((cJSON *)obj, "cover"), out->cover_uri,
		sizeof out->cover_uri);
	playlist_cover_from_obj(cJSON_GetObjectItemCaseSensitive((cJSON *)obj, "coverWithoutText"), out->cover_uri,
		sizeof out->cover_uri);
	if (!out->cover_uri[0])
		json_str2(obj, "ogImage", "og_image", out->cover_uri, sizeof out->cover_uri);

	out->track_count = json_int2(obj, "trackCount", "track_count", 0);
	out->likes_count = json_int2(obj, "likesCount", "likes_count", 0);
	out->category = category;
	out->is_mine = is_mine;
	out->is_liked = is_liked;
	return 0;
}

static int playlist_list_find(const YmPlaylistList *list, const char *key)
{
	if (!key || !key[0])
		return -1;
	for (int i = 0; i < list->count; i++)
		if (strcmp(list->items[i].key, key) == 0)
			return i;
	return -1;
}

static void playlist_list_add(YmPlaylistList *list, const YmPlaylist *pl)
{
	if (!pl->key[0])
		return;
	const int idx = playlist_list_find(list, pl->key);
	if (idx >= 0) {
		if (pl->is_mine)
			list->items[idx].is_mine = 1;
		if (pl->is_liked)
			list->items[idx].is_liked = 1;
		if (!list->items[idx].cover_uri[0] && pl->cover_uri[0])
			snprintf(list->items[idx].cover_uri, sizeof list->items[idx].cover_uri, "%s", pl->cover_uri);
		if (!list->items[idx].subtitle[0] && pl->subtitle[0])
			snprintf(list->items[idx].subtitle, sizeof list->items[idx].subtitle, "%s", pl->subtitle);
		return;
	}
	if (list->count >= YM_MAX_PLAYLISTS)
		return;
	list->items[list->count++] = *pl;
}

static void append_generated_playlist(const cJSON *gp, YmPlaylistList *out)
{
	if (!cJSON_IsObject(gp) || out->count >= YM_MAX_PLAYLISTS)
		return;
	if (!json_bool(gp, "ready", 1))
		return;
	char gtype[32] = { 0 };
	char pdesc[192] = { 0 };
	json_str(gp, "type", gtype, sizeof gtype);
	json_str2(gp, "previewDescription", "preview_description", pdesc, sizeof pdesc);
	const cJSON *data = cJSON_GetObjectItemCaseSensitive((cJSON *)gp, "data");
	if (!cJSON_IsObject(data))
		data = gp;
	YmPlaylist pl;
	if (playlist_fill(data, &pl, pdesc, gtype, YM_PL_PERSONAL, 0, 0) == 0)
		playlist_list_add(out, &pl);
}

static int playlists_fetch_batch(
	const char *token, const char keys[][68], int n, YmPlaylistCategory category, YmPlaylistList *out,
	YmProgress *progress, char *err, size_t err_cap)
{
	if (n <= 0)
		return 0;
	const int take = n > YM_MAX_PLAYLISTS ? YM_MAX_PLAYLISTS : n;
	const size_t cap = 16u + (size_t)take * 80u;
	char *const form = malloc(cap);
	if (!form) {
		if (err && err_cap)
			snprintf(err, err_cap, "плейлисты: нехватка памяти");
		return -1;
	}
	size_t used = 0;
	form[0] = '\0';
	for (int i = 0; i < take; i++) {
		char enc[96] = { 0 };
		url_encode(keys[i], enc, sizeof enc);
		const int w = snprintf(form + used, cap - used, "%splaylist-ids=%s", used ? "&" : "", enc);
		if (w < 0 || (size_t)w >= cap - used)
			break;
		used += (size_t)w;
	}
	char url[128];
	snprintf(url, sizeof url, "%s/playlists/list", API_BASE);
	YmBuffer body = { 0 };
	const int hrc = ym_http_post_form_ex(url, form, token, &body, progress, 20);
	free(form);
	if (hrc != 0 || body.http_code != 200) {
		set_err(err, err_cap, "плейлисты", &body);
		ym_buffer_free(&body);
		return -1;
	}
	cJSON *const root = parse_body(&body, err, err_cap, "плейлисты");
	ym_buffer_free(&body);
	if (!root)
		return -1;
	const cJSON *arr = cJSON_IsArray(root) ? root : cJSON_GetObjectItemCaseSensitive(root, "result");
	if (cJSON_IsArray(arr)) {
		const cJSON *item = NULL;
		cJSON_ArrayForEach(item, (cJSON *)arr) {
			YmPlaylist pl;
			if (playlist_fill(item, &pl, NULL, NULL, category, 0, 0) == 0)
				playlist_list_add(out, &pl);
		}
	}
	cJSON_Delete(root);
	return 0;
}

static void playlists_fetch_by_ids(const char *token, const cJSON *ids_arr, YmPlaylistCategory category,
	YmPlaylistList *out, YmProgress *progress)
{
	if (!cJSON_IsArray(ids_arr) || out->count >= YM_MAX_PLAYLISTS)
		return;
	const int want = YM_MAX_PLAYLISTS - out->count;
	char keys[YM_MAX_PLAYLISTS][68];
	int kn = 0;
	const cJSON *pid = NULL;
	cJSON_ArrayForEach(pid, (cJSON *)ids_arr) {
		if (kn >= want)
			break;
		char puid[32] = { 0 };
		char pkind[24] = { 0 };
		json_str(pid, "uid", puid, sizeof puid);
		json_str(pid, "kind", pkind, sizeof pkind);
		if (!puid[0] || !pkind[0])
			continue;
		snprintf(keys[kn], sizeof keys[kn], "%s:%s", puid, pkind);
		if (playlist_list_find(out, keys[kn]) >= 0)
			continue;
		int dup = 0;
		for (int j = 0; j < kn; j++) {
			if (strcmp(keys[j], keys[kn]) == 0) {
				dup = 1;
				break;
			}
		}
		if (!dup)
			kn++;
	}
	for (int off = 0; off < kn && out->count < YM_MAX_PLAYLISTS; off += 20) {
		if (progress && progress->cancel)
			return;
		const int chunk = (kn - off) > 20 ? 20 : (kn - off);
		(void)playlists_fetch_batch(token, keys + off, chunk, category, out, progress, NULL, 0);
	}
}

static void playlists_fetch_tag(const char *token, const char *tag_id, YmPlaylistCategory category,
	YmPlaylistList *out, YmProgress *progress, int *any_ok, char *err, size_t err_cap)
{
	if (!tag_id || !tag_id[0] || out->count >= YM_MAX_PLAYLISTS || (progress && progress->cancel))
		return;
	char enc[192];
	url_encode(tag_id, enc, sizeof enc);
	char url[288];
	snprintf(url, sizeof url, "%s/tags/%s/playlist-ids", API_BASE, enc);
	YmBuffer body = { 0 };
	const int before = out->count;
	const int hrc = ym_http_get_ex(url, token, YM_CLIENT_HDR, &body, progress, 12);
	if (hrc == 0 && body.http_code == 200) {
		if (any_ok)
			*any_ok = 1;
		cJSON *const root = parse_body(&body, NULL, 0, "tag");
		ym_buffer_free(&body);
		if (root) {
			const cJSON *const payload = payload_of(root);
			const cJSON *ids = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "ids");
			if (!cJSON_IsArray(ids)) {
				const cJSON *res = cJSON_GetObjectItemCaseSensitive(root, "result");
				if (cJSON_IsArray(res))
					ids = res;
			}
			playlists_fetch_by_ids(token, ids, category, out, progress);
			cJSON_Delete(root);
		}
		xsdk_log_write("ym360: playlists tag '%s' -> +%d", tag_id, out->count - before);
		return;
	}
	xsdk_log_write("ym360: playlists tag '%s' HTTP %d rc=%d", tag_id, body.http_code, hrc);
	if (any_ok && !*any_ok)
		set_err(err, err_cap, "новогодние плейлисты", &body);
	ym_buffer_free(&body);
}

// Lowercases ASCII and Cyrillic UTF-8 (А-Я -> а-я, Ё/ё -> е) for keyword matching against metatag trees.
static void utf8_fold_ru_ascii(const char *src, char *dst, size_t cap)
{
	if (!dst || cap == 0)
		return;
	size_t o = 0;
	const unsigned char *p = (const unsigned char *)(src ? src : "");
	while (*p && o + 2 < cap) {
		const unsigned char c0 = p[0];
		if (c0 < 0x80u) {
			dst[o++] = (c0 >= 'A' && c0 <= 'Z') ? (char)(c0 - 'A' + 'a') : (char)c0;
			p++;
		} else if (c0 == 0xD0u && p[1]) {
			const unsigned char c1 = p[1];
			if (c1 == 0x81u) { // Ё -> е
				dst[o++] = (char)0xD0u;
				dst[o++] = (char)0xB5u;
			} else if (c1 >= 0x90u && c1 <= 0x9Fu) { // А..П -> а..п
				dst[o++] = (char)0xD0u;
				dst[o++] = (char)(c1 + 0x20u);
			} else if (c1 >= 0xA0u && c1 <= 0xAFu) { // Р..Я -> р..я
				dst[o++] = (char)0xD1u;
				dst[o++] = (char)(c1 - 0x20u);
			} else {
				dst[o++] = (char)c0;
				dst[o++] = (char)c1;
			}
			p += 2;
		} else if (c0 == 0xD1u && p[1] == 0x91u) { // ё -> е
			dst[o++] = (char)0xD0u;
			dst[o++] = (char)0xB5u;
			p += 2;
		} else {
			dst[o++] = (char)c0;
			p++;
		}
	}
	dst[o] = '\0';
}

static int ny_keyword_tier(const char *raw)
{
	if (!raw || !raw[0])
		return 0;
	char buf[256];
	utf8_fold_ru_ascii(raw, buf, sizeof buf);
	static const char *const festive[] = {
		"новогодн", "новый год", "нового год", "новому год", "новым год", "рождеств", "дед мороз", "снегуроч",
		"мандарин", "елоч", "new year", "newyear", "new-year", "christmas", "xmas", "holiday",
	};
	for (size_t i = 0; i < sizeof festive / sizeof festive[0]; i++) {
		if (strstr(buf, festive[i]))
			return 2;
	}
	static const char *const wintry[] = { "зимн", "зима", "зимой", "winter", "снежн" };
	for (size_t i = 0; i < sizeof wintry / sizeof wintry[0]; i++) {
		if (strstr(buf, wintry[i]))
			return 1;
	}
	return 0;
}

static void collect_ny_metatags_rec(
	const cJSON *leaves, int depth, char tags[][160], int tiers[], int *count, int max_n)
{
	if (!cJSON_IsArray(leaves) || depth > 6 || *count >= max_n)
		return;
	const cJSON *leaf = NULL;
	cJSON_ArrayForEach(leaf, (cJSON *)leaves) {
		if (!cJSON_IsObject(leaf) || *count >= max_n)
			break;
		char tag[160] = { 0 };
		char title[160] = { 0 };
		json_str(leaf, "tag", tag, sizeof tag);
		json_str(leaf, "title", title, sizeof title);
		int tier = ny_keyword_tier(tag);
		const int ttitle = ny_keyword_tier(title);
		if (ttitle > tier)
			tier = ttitle;
		if (tier > 0 && tag[0]) {
			int dup = 0;
			for (int i = 0; i < *count; i++) {
				if (strcmp(tags[i], tag) == 0) {
					if (tier > tiers[i])
						tiers[i] = tier;
					dup = 1;
					break;
				}
			}
			if (!dup && *count < max_n) {
				snprintf(tags[*count], 160, "%s", tag);
				tiers[*count] = tier;
				(*count)++;
			}
		}
		collect_ny_metatags_rec(
			cJSON_GetObjectItemCaseSensitive((cJSON *)leaf, "leaves"), depth + 1, tags, tiers, count, max_n);
	}
}

static void playlists_fetch_metatag(
	const char *token, const char *tag, YmPlaylistCategory category, YmPlaylistList *out, YmProgress *progress,
	int *any_ok)
{
	if (!tag || !tag[0] || out->count >= YM_MAX_PLAYLISTS || (progress && progress->cancel))
		return;
	// Metatag IDs are often Russian phrases (e.g. "Весенняя музыка") and must be percent-encoded in the path.
	char enc[512];
	url_encode(tag, enc, sizeof enc);
	char url[640];
	snprintf(url, sizeof url, "%s/metatags/%s/playlists?offset=0&limit=25&sortBy=popular&withLikesCount=true",
		API_BASE, enc);
	YmBuffer body = { 0 };
	const int before = out->count;
	const int hrc = ym_http_get_ex(url, token, YM_CLIENT_HDR, &body, progress, 12);
	if (hrc == 0 && body.http_code == 200) {
		if (any_ok)
			*any_ok = 1;
		cJSON *const root = parse_body(&body, NULL, 0, "metatag");
		ym_buffer_free(&body);
		if (root) {
			const cJSON *const payload = payload_of(root);
			const cJSON *arr = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "playlists");
			if (cJSON_IsArray(arr)) {
				const cJSON *item = NULL;
				cJSON_ArrayForEach(item, (cJSON *)arr) {
					if (out->count >= YM_MAX_PLAYLISTS)
						break;
					const cJSON *pobj = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "playlist");
					if (!cJSON_IsObject(pobj))
						pobj = item;
					YmPlaylist pl;
					if (playlist_fill(pobj, &pl, NULL, NULL, category, 0, 0) == 0)
						playlist_list_add(out, &pl);
				}
			}
			cJSON_Delete(root);
		}
		xsdk_log_write("ym360: playlists metatag '%.48s' -> +%d", tag, out->count - before);
		return;
	}
	xsdk_log_write("ym360: playlists metatag '%.48s' HTTP %d rc=%d", tag, body.http_code, hrc);
	ym_buffer_free(&body);
}

static void playlists_fetch_search(const char *token, const char *query, YmPlaylistCategory category,
	YmPlaylistList *out, YmProgress *progress, int *any_ok, char *err, size_t err_cap)
{
	if (!query || !query[0] || out->count >= YM_MAX_PLAYLISTS || (progress && progress->cancel))
		return;
	char enc[256];
	url_encode(query, enc, sizeof enc);
	char url[384];
	snprintf(url, sizeof url, "%s/search?text=%s&nocorrect=false&type=playlist&page=0", API_BASE, enc);
	YmBuffer body = { 0 };
	const int before = out->count;
	const int hrc = ym_http_get_ex(url, token, NULL, &body, progress, 12);
	if (hrc == 0 && body.http_code == 200) {
		if (any_ok)
			*any_ok = 1;
		cJSON *const root = parse_body(&body, NULL, 0, "search/playlist");
		ym_buffer_free(&body);
		if (root) {
			const cJSON *const payload = payload_of(root);
			const cJSON *const pls = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "playlists");
			const cJSON *items = pls ? cJSON_GetObjectItemCaseSensitive((cJSON *)pls, "items") : NULL;
			if (!cJSON_IsArray(items) && pls)
				items = cJSON_GetObjectItemCaseSensitive((cJSON *)pls, "results");
			if (cJSON_IsArray(items)) {
				const cJSON *item = NULL;
				cJSON_ArrayForEach(item, (cJSON *)items) {
					if (out->count >= YM_MAX_PLAYLISTS)
						break;
					YmPlaylist pl;
					if (playlist_fill(item, &pl, NULL, NULL, category, 0, 0) == 0 && pl.track_count > 0)
						playlist_list_add(out, &pl);
				}
			}
			cJSON_Delete(root);
		}
		xsdk_log_write("ym360: playlists search '%s' -> +%d", query, out->count - before);
		return;
	}
	xsdk_log_write("ym360: playlists search '%s' HTTP %d rc=%d", query, body.http_code, hrc);
	if (any_ok && !*any_ok)
		set_err(err, err_cap, "новогодние плейлисты", &body);
	ym_buffer_free(&body);
}

static void append_landing_blocks(const cJSON *payload, YmPlaylistCategory category, YmPlaylistList *out)
{
	const cJSON *const blocks = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "blocks");
	if (!cJSON_IsArray(blocks))
		return;
	const cJSON *blk = NULL;
	cJSON_ArrayForEach(blk, (cJSON *)blocks) {
		const cJSON *const entities = cJSON_GetObjectItemCaseSensitive((cJSON *)blk, "entities");
		if (!cJSON_IsArray(entities))
			continue;
		const cJSON *ent = NULL;
		cJSON_ArrayForEach(ent, (cJSON *)entities) {
			if (out->count >= YM_MAX_PLAYLISTS)
				break;
			const cJSON *const data = cJSON_GetObjectItemCaseSensitive((cJSON *)ent, "data");
			if (!cJSON_IsObject(data))
				continue;
			if (category == YM_PL_PERSONAL) {
				append_generated_playlist(data, out);
				continue;
			}
			// Editorial entity may contain the Playlist directly in `data` or nested under `data.data`.
			const cJSON *const inner = cJSON_GetObjectItemCaseSensitive((cJSON *)data, "data");
			const cJSON *const src = cJSON_IsObject(inner) ? inner : data;
			char pdesc[192] = { 0 };
			json_str2(data, "previewDescription", "preview_description", pdesc, sizeof pdesc);
			if (!pdesc[0])
				json_str(data, "description", pdesc, sizeof pdesc);
			YmPlaylist pl;
			if (playlist_fill(src, &pl, pdesc[0] ? pdesc : NULL, NULL, YM_PL_EDITORIAL, 0, 0) == 0)
				playlist_list_add(out, &pl);
		}
	}
}

int ym_playlists_catalog(const char *token, YmPlaylistCategory category, YmPlaylistList *out, YmProgress *progress,
	char *err, size_t err_cap)
{
	memset(out, 0, sizeof *out);
	int any_ok = 0;

	if (category == YM_PL_PERSONAL) {
		// 1) Primary: landing3 personalplaylists block.
		char url[220];
		snprintf(url, sizeof url, "%s/landing3?blocks=personalplaylists", API_BASE);
		YmBuffer body = { 0 };
		if (ym_http_get_ex(url, token, YM_CLIENT_HDR, &body, progress, 15) == 0 && body.http_code == 200) {
			any_ok = 1;
			cJSON *const root = parse_body(&body, NULL, 0, "landing3");
			if (root) {
				append_landing_blocks(payload_of(root), YM_PL_PERSONAL, out);
				cJSON_Delete(root);
			}
		} else if (!any_ok) {
			set_err(err, err_cap, "плейлисты", &body);
		}
		ym_buffer_free(&body);
		if (progress && progress->cancel)
			return -1;

		// 2) Fallback: /feed generatedPlaylists.
		if (out->count == 0) {
			snprintf(url, sizeof url, "%s/feed", API_BASE);
			if (ym_http_get_ex(url, token, YM_CLIENT_HDR, &body, progress, 15) == 0 && body.http_code == 200) {
				any_ok = 1;
				cJSON *const root = parse_body(&body, NULL, 0, "feed");
				if (root) {
					const cJSON *const payload = payload_of(root);
					const cJSON *gps = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "generatedPlaylists");
					if (!cJSON_IsArray(gps))
						gps = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "generated_playlists");
					if (cJSON_IsArray(gps)) {
						const cJSON *gp = NULL;
						cJSON_ArrayForEach(gp, (cJSON *)gps)
							append_generated_playlist(gp, out);
					}
					cJSON_Delete(root);
				}
			} else if (!any_ok) {
				set_err(err, err_cap, "плейлисты", &body);
			}
			ym_buffer_free(&body);
		}
		if (progress && progress->cancel)
			return -1;

		// 3) Secondary fallback: direct personal playlist endpoints.
		if (out->count == 0) {
			static const char *const ids[] = { "daily", "recentTracks", "neverHeard", "missedLikes", "origin" };
			for (size_t i = 0; i < sizeof ids / sizeof ids[0]; i++) {
				if (progress && progress->cancel)
					return -1;
				snprintf(url, sizeof url, "%s/playlists/personal/%s", API_BASE, ids[i]);
				if (ym_http_get_ex(url, token, YM_CLIENT_HDR, &body, progress, 12) == 0 && body.http_code == 200) {
					any_ok = 1;
					cJSON *const root = parse_body(&body, NULL, 0, "personal");
					if (root) {
						append_generated_playlist(payload_of(root), out);
						cJSON_Delete(root);
					}
				}
				ym_buffer_free(&body);
			}
		}
		return (any_ok || out->count > 0) ? 0 : -1;
	}

	if (category == YM_PL_EDITORIAL) {
		char url[220];
		snprintf(url, sizeof url, "%s/landing3?blocks=new-playlists,playlists", API_BASE);
		YmBuffer body = { 0 };
		if (ym_http_get_ex(url, token, YM_CLIENT_HDR, &body, progress, 15) == 0 && body.http_code == 200) {
			any_ok = 1;
			cJSON *const root = parse_body(&body, NULL, 0, "landing3");
			if (root) {
				append_landing_blocks(payload_of(root), YM_PL_EDITORIAL, out);
				cJSON_Delete(root);
			}
		} else {
			set_err(err, err_cap, "подборки", &body);
		}
		ym_buffer_free(&body);
		if (progress && progress->cancel)
			return -1;

		// Supplement / fallback: /landing3/new-playlists returns PlaylistId pairs; resolve via POST /playlists/list.
		if (out->count < 12) {
			snprintf(url, sizeof url, "%s/landing3/new-playlists", API_BASE);
			if (ym_http_get_ex(url, token, YM_CLIENT_HDR, &body, progress, 15) == 0 && body.http_code == 200) {
				any_ok = 1;
				cJSON *const root = parse_body(&body, NULL, 0, "new-playlists");
				if (root) {
					const cJSON *const payload = payload_of(root);
					const cJSON *arr = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "newPlaylists");
					if (!cJSON_IsArray(arr))
						arr = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "new_playlists");
					if (cJSON_IsArray(arr)) {
						char keys[YM_MAX_PLAYLISTS][68];
						int kn = 0;
						const cJSON *pid = NULL;
						cJSON_ArrayForEach(pid, (cJSON *)arr) {
							if (kn >= YM_MAX_PLAYLISTS)
								break;
							char puid[32] = { 0 };
							char pkind[24] = { 0 };
							json_str(pid, "uid", puid, sizeof puid);
							json_str(pid, "kind", pkind, sizeof pkind);
							if (!puid[0] || !pkind[0])
								continue;
							snprintf(keys[kn], sizeof keys[kn], "%s:%s", puid, pkind);
							if (playlist_list_find(out, keys[kn]) < 0)
								kn++;
						}
						if (kn > 0 && !(progress && progress->cancel))
							(void)playlists_fetch_batch(token, keys, kn, YM_PL_EDITORIAL, out, progress, NULL, 0);
					}
					cJSON_Delete(root);
				}
			} else if (!any_ok) {
				set_err(err, err_cap, "подборки", &body);
			}
			ym_buffer_free(&body);
		}
		if (progress && progress->cancel)
			return -1;
		return (any_ok || out->count > 0) ? 0 : -1;
	}

	if (category == YM_PL_NEWYEAR) {
		// 1) Official curated New Year tag (/tags/newyear/playlist-ids -> POST /playlists/list).
		playlists_fetch_tag(token, "newyear", YM_PL_NEWYEAR, out, progress, &any_ok, err, err_cap);
		if (progress && progress->cancel)
			return -1;

		// 2) Live metatag tree (/landing3/metatags): match festive/New Year (tier 2) and winter (tier 1) leaves.
		if (out->count < 20) {
			char url[160];
			snprintf(url, sizeof url, "%s/landing3/metatags", API_BASE);
			YmBuffer body = { 0 };
			const int hrc = ym_http_get_ex(url, token, YM_CLIENT_HDR, &body, progress, 12);
			char tags[12][160];
			int tiers[12];
			int tn = 0;
			if (hrc == 0 && body.http_code == 200) {
				any_ok = 1;
				cJSON *const root = parse_body(&body, NULL, 0, "metatags");
				if (root) {
					const cJSON *const payload = payload_of(root);
					const cJSON *const trees = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "trees");
					if (cJSON_IsArray(trees)) {
						const cJSON *tree = NULL;
						cJSON_ArrayForEach(tree, (cJSON *)trees) {
							collect_ny_metatags_rec(
								cJSON_GetObjectItemCaseSensitive((cJSON *)tree, "leaves"), 0, tags, tiers, &tn, 12);
						}
					}
					cJSON_Delete(root);
				}
			} else if (!any_ok) {
				set_err(err, err_cap, "новогодние плейлисты", &body);
			}
			const int code = body.http_code;
			ym_buffer_free(&body);
			xsdk_log_write("ym360: metatags tree HTTP %d rc=%d matched=%d", code, hrc, tn);

			int fetched_t2 = 0;
			for (int i = 0; i < tn && fetched_t2 < 3 && out->count < YM_MAX_PLAYLISTS; i++) {
				if (progress && progress->cancel)
					return -1;
				if (tiers[i] != 2)
					continue;
				playlists_fetch_metatag(token, tags[i], YM_PL_NEWYEAR, out, progress, &any_ok);
				fetched_t2++;
			}
			// Fall back to winter leaves only if festive ones are scarce.
			int fetched_t1 = 0;
			for (int i = 0; i < tn && fetched_t1 < 2 && out->count < 16; i++) {
				if (progress && progress->cancel)
					return -1;
				if (tiers[i] != 1)
					continue;
				playlists_fetch_metatag(token, tags[i], YM_PL_NEWYEAR, out, progress, &any_ok);
				fetched_t1++;
			}
		}
		if (progress && progress->cancel)
			return -1;

		// 3) Guaranteed fallback/top-up via playlist search when seasonal tags/metatags return few items.
		if (out->count < 20)
			playlists_fetch_search(token, "Новый год", YM_PL_NEWYEAR, out, progress, &any_ok, err, err_cap);
		if (progress && progress->cancel)
			return -1;
		if (out->count < 16)
			playlists_fetch_search(token, "Новогодние песни", YM_PL_NEWYEAR, out, progress, &any_ok, err, err_cap);
		if (progress && progress->cancel)
			return -1;
		return (any_ok || out->count > 0) ? 0 : -1;
	}

	// YM_PL_MINE: user's own playlists + liked playlists.
	char uid[32] = { 0 };
	if (resolve_uid(token, uid, sizeof uid, err, err_cap) != 0)
		return -1;
	char url[200];
	YmBuffer body = { 0 };

	snprintf(url, sizeof url, "%s/users/%s/playlists/list", API_BASE, uid);
	if (ym_http_get_ex(url, token, NULL, &body, progress, 15) == 0 && body.http_code == 200) {
		any_ok = 1;
		cJSON *const root = parse_body(&body, NULL, 0, "playlists/list");
		if (root) {
			const cJSON *arr = cJSON_IsArray(root) ? root : cJSON_GetObjectItemCaseSensitive(root, "result");
			if (cJSON_IsArray(arr)) {
				const cJSON *item = NULL;
				cJSON_ArrayForEach(item, (cJSON *)arr) {
					YmPlaylist pl;
					if (playlist_fill(item, &pl, NULL, NULL, YM_PL_MINE, 1, 0) == 0) {
						// Skip kind=3 ("Мне нравится") when returned, since it already has its own sidebar entry.
						if (strcmp(pl.kind, "3") == 0)
							continue;
						playlist_list_add(out, &pl);
					}
				}
			}
			cJSON_Delete(root);
		}
	} else {
		set_err(err, err_cap, "мои плейлисты", &body);
	}
	ym_buffer_free(&body);
	if (progress && progress->cancel)
		return -1;

	snprintf(url, sizeof url, "%s/users/%s/likes/playlists", API_BASE, uid);
	if (ym_http_get_ex(url, token, NULL, &body, progress, 15) == 0 && body.http_code == 200) {
		any_ok = 1;
		cJSON *const root = parse_body(&body, NULL, 0, "likes/playlists");
		if (root) {
			const cJSON *arr = cJSON_IsArray(root) ? root : cJSON_GetObjectItemCaseSensitive(root, "result");
			if (cJSON_IsArray(arr)) {
				const cJSON *item = NULL;
				cJSON_ArrayForEach(item, (cJSON *)arr) {
					const cJSON *pobj = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "playlist");
					if (!cJSON_IsObject(pobj))
						pobj = item;
					YmPlaylist pl;
					if (playlist_fill(pobj, &pl, NULL, NULL, YM_PL_MINE, 0, 1) == 0)
						playlist_list_add(out, &pl);
				}
			}
			cJSON_Delete(root);
		}
	} else if (!any_ok) {
		set_err(err, err_cap, "лайкнутые плейлисты", &body);
	}
	ym_buffer_free(&body);
	if (progress && progress->cancel)
		return -1;
	return (any_ok || out->count > 0) ? 0 : -1;
}

int ym_playlist_tracks(const char *token, const char *owner_uid, const char *kind, const char *uuid,
	YmPlaylist *meta_out, YmTrackList *tracks_out, YmProgress *progress, char *err, size_t err_cap)
{
	if (tracks_out)
		tracks_out->count = 0;
	if ((!owner_uid || !owner_uid[0] || !kind || !kind[0]) && (!uuid || !uuid[0])) {
		if (err && err_cap)
			snprintf(err, err_cap, "плейлист: пустой идентификатор");
		return -1;
	}
	char url[256];
	if (owner_uid && owner_uid[0] && kind && kind[0])
		snprintf(url, sizeof url, "%s/users/%s/playlists/%s?rich-tracks=true", API_BASE, owner_uid, kind);
	else
		snprintf(url, sizeof url, "%s/playlist/%s", API_BASE, uuid);

	YmBuffer body = { 0 };
	if ((ym_http_get_ex(url, token, YM_CLIENT_HDR, &body, progress, 25) != 0 || body.http_code == 400) &&
		!(progress && progress->cancel) && owner_uid && owner_uid[0] && kind && kind[0]) {
		ym_buffer_free(&body);
		snprintf(url, sizeof url, "%s/users/%s/playlists/%s", API_BASE, owner_uid, kind);
		(void)ym_http_get_ex(url, token, YM_CLIENT_HDR, &body, progress, 25);
	}
	if (body.http_code != 200) {
		set_err(err, err_cap, "плейлист", &body);
		ym_buffer_free(&body);
		return -1;
	}
	cJSON *const root = parse_body(&body, err, err_cap, "плейлист");
	ym_buffer_free(&body);
	if (!root)
		return -1;
	const cJSON *const payload = payload_of(root);
	if (meta_out) {
		const YmPlaylistCategory prev_cat = meta_out->category;
		const int prev_mine = meta_out->is_mine;
		const int prev_liked = meta_out->is_liked;
		char prev_sub[192];
		snprintf(prev_sub, sizeof prev_sub, "%s", meta_out->subtitle);
		YmPlaylist parsed;
		if (playlist_fill(payload, &parsed, NULL, NULL, prev_cat, prev_mine, prev_liked) == 0) {
			if (!parsed.subtitle[0] && prev_sub[0])
				snprintf(parsed.subtitle, sizeof parsed.subtitle, "%s", prev_sub);
			*meta_out = parsed;
		}
	}
	if (tracks_out) {
		const cJSON *const tracks = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "tracks");
		if (cJSON_IsArray(tracks)) {
			LikedRef missing[YM_MAX_TRACKS];
			int miss_n = 0;
			int have_full = 0;
			const cJSON *el = NULL;
			cJSON_ArrayForEach(el, (cJSON *)tracks) {
				if (tracks_out->count + miss_n >= YM_MAX_TRACKS)
					break;
				const cJSON *const tobj = cJSON_GetObjectItemCaseSensitive((cJSON *)el, "track");
				if (cJSON_IsObject(tobj)) {
					if (tracks_out->count < YM_MAX_TRACKS) {
						YmTrack *const dst = &tracks_out->items[tracks_out->count];
						if (track_fill(tobj, dst) == 0 && dst->title[0]) {
							tracks_out->count++;
							have_full = 1;
						}
					}
				} else if (!have_full) {
					// TrackShort without embedded track: collect id[:albumId] for batch lookup via /tracks.
					char tid[24] = { 0 };
					json_str(el, "id", tid, sizeof tid);
					if (!tid[0])
						continue;
					snprintf(missing[miss_n].id, sizeof missing[miss_n].id, "%s", tid);
					json_str2(el, "albumId", "album_id", missing[miss_n].album_id,
						sizeof missing[miss_n].album_id);
					miss_n++;
				}
			}
			cJSON_Delete(root);
			if (miss_n > 0 && tracks_out->count == 0) {
				// Fetch in chunks of 50 to keep POST form & response sizes modest on 512 MB RAM.
				for (int off = 0; off < miss_n; off += 50) {
					if (progress && progress->cancel)
						return -1;
					const int chunk = (miss_n - off) > 50 ? 50 : (miss_n - off);
					if (fetch_tracks_batch_ex(token, missing + off, chunk, 0, progress, tracks_out, err, err_cap) !=
						0) {
						return tracks_out->count > 0 ? 0 : -1;
					}
				}
			}
			return 0;
		}
	}
	cJSON_Delete(root);
	return 0;
}

int ym_playlist_set_liked(
	const char *token, const char *owner_uid, const char *kind, int liked, char *err, size_t err_cap)
{
	if (!owner_uid || !owner_uid[0] || !kind || !kind[0]) {
		if (err && err_cap)
			snprintf(err, err_cap, "плейлист: пустой идентификатор");
		return -1;
	}
	char uid[32] = { 0 };
	if (resolve_uid(token, uid, sizeof uid, err, err_cap) != 0)
		return -1;
	YmBuffer body = { 0 };
	char url[200];
	snprintf(url, sizeof url, "%s/users/%s/likes/playlists/%s", API_BASE, uid,
		liked ? "add-multiple" : "remove");
	char raw_id[64];
	char enc_id[96] = { 0 };
	snprintf(raw_id, sizeof raw_id, "%s:%s", owner_uid, kind);
	url_encode(raw_id, enc_id, sizeof enc_id);
	char form[128];
	snprintf(form, sizeof form, "playlist-ids=%s", enc_id);
	const int http_rc = ym_http_post_form_auth(url, form, token, &body);
	const int shown = body.len < 160 ? (int)body.len : 160;
	xsdk_log_write("ym360: playlist_set_liked id=%s liked=%d rc=%d http=%d body=%.*s", raw_id, liked, http_rc,
		body.http_code, shown, body.data ? (const char *)body.data : "");
	if (http_rc != 0 || body.http_code < 200 || body.http_code >= 300) {
		set_err(err, err_cap, liked ? "сохранение плейлиста" : "удаление плейлиста из избранного", &body);
		ym_buffer_free(&body);
		return -1;
	}
	ym_buffer_free(&body);
	return 0;
}

int ym_track_set_liked(const char *token, const char *track_id, const char *album_id, int liked, char *err,
	size_t err_cap)
{
	char uid[32] = { 0 };
	if (resolve_uid(token, uid, sizeof uid, err, err_cap) != 0)
		return -1;

	YmBuffer body = { 0 };
	char url[192];
	snprintf(url, sizeof url, "%s/users/%s/likes/tracks/%s", API_BASE, uid,
		liked ? "add-multiple" : "remove");
	char form[96];
	if (album_id && album_id[0])
		snprintf(form, sizeof form, "track-ids=%s%%3A%s", track_id, album_id);
	else
		snprintf(form, sizeof form, "track-ids=%s", track_id);
	if (ym_http_post_form_auth(url, form, token, &body) != 0 || body.http_code < 200 || body.http_code >= 300) {
		set_err(err, err_cap, liked ? "добавление в избранное" : "удаление из избранного", &body);
		ym_buffer_free(&body);
		return -1;
	}
	ym_buffer_free(&body);
	return 0;
}

int ym_play_audio(const char *token, const char *track_id, const char *album_id, const char *play_id,
	const char *from_label, int duration_s, double played_s, double end_pos_s, const char *timestamp_iso,
	YmProgress *progress)
{
	if (!token || !token[0] || !track_id || !track_id[0])
		return -1;
	char uid[32] = { 0 };
	if (resolve_uid(token, uid, sizeof uid, NULL, 0) != 0)
		return -1;

	char ts[40];
	char now_ts[40];
	if (timestamp_iso && timestamp_iso[0])
		snprintf(ts, sizeof ts, "%s", timestamp_iso);
	else
		ym_http_utc_iso(ts, sizeof ts);
	ym_http_utc_iso(now_ts, sizeof now_ts);

	char enc_tid[64] = { 0 };
	char enc_alb[64] = { 0 };
	char enc_pid[128] = { 0 };
	char enc_from[160] = { 0 };
	char enc_ts[96] = { 0 };
	char enc_now[96] = { 0 };
	url_encode(track_id, enc_tid, sizeof enc_tid);
	if (album_id && album_id[0])
		url_encode(album_id, enc_alb, sizeof enc_alb);
	url_encode(play_id ? play_id : "", enc_pid, sizeof enc_pid);
	url_encode((from_label && from_label[0]) ? from_label : "ym360", enc_from, sizeof enc_from);
	url_encode(ts, enc_ts, sizeof enc_ts);
	url_encode(now_ts, enc_now, sizeof enc_now);

	if (duration_s < 0)
		duration_s = 0;
	if (played_s < 0.0)
		played_s = 0.0;
	if (end_pos_s < 0.0)
		end_pos_s = 0.0;
	if (duration_s > 0 && end_pos_s > (double)duration_s)
		end_pos_s = (double)duration_s;

	char form[1024];
	int n = snprintf(form, sizeof form,
		"track-id=%s&from-cache=False&from=%s&play-id=%s&uid=%s&timestamp=%s"
		"&track-length-seconds=%d&total-played-seconds=%.1f&end-position-seconds=%.1f&client-now=%s",
		enc_tid, enc_from, enc_pid, uid, enc_ts, duration_s, played_s, end_pos_s, enc_now);
	if (n > 0 && (size_t)n < sizeof form && enc_alb[0])
		snprintf(form + n, sizeof form - (size_t)n, "&album-id=%s", enc_alb);

	char url[128];
	snprintf(url, sizeof url, "%s/play-audio", API_BASE);
	YmBuffer body = { 0 };
	const int hrc = ym_http_post_form_ex(url, form, token, &body, progress, 6);
	if (hrc != 0 || body.http_code < 200 || body.http_code >= 300) {
		if (!progress || !progress->cancel)
			xsdk_log_write("ym360: play-audio fail id=%s http=%d body=%.*s", track_id, body.http_code,
				(int)(body.len < 100 ? body.len : 100), body.data ? (const char *)body.data : body.error);
		ym_buffer_free(&body);
		return -1;
	}
	xsdk_log_write("ym360: play-audio ok id=%s played=%.1f/%ds", track_id, played_s, duration_s);
	ym_buffer_free(&body);
	return 0;
}

int ym_dislikes_tracks_ids(const char *token, YmLikedIds *ids_out, char *err, size_t err_cap)
{
	if (!ids_out)
		return -1;
	ids_out->count = 0;
	ids_out->total = 0;
	ids_out->valid = 0;
	char uid[32] = { 0 };
	if (resolve_uid(token, uid, sizeof uid, err, err_cap) != 0)
		return -1;

	char url[192];
	snprintf(url, sizeof url, "%s/users/%s/dislikes/tracks", API_BASE, uid);
	YmBuffer body = { 0 };
	if (ym_http_get(url, token, &body) != 0 || body.http_code != 200) {
		set_err(err, err_cap, "дизлайки", &body);
		ym_buffer_free(&body);
		return -1;
	}
	cJSON *const root = parse_body(&body, err, err_cap, "дизлайки");
	if (!root) {
		ym_buffer_free(&body);
		return -1;
	}
	const cJSON *const res = cJSON_GetObjectItemCaseSensitive((cJSON *)root, "result");
	const cJSON *tracks = cJSON_IsArray(res) ? res : (cJSON_IsArray(root) ? root : NULL);
	if (!tracks) {
		const cJSON *const payload = payload_of(root);
		if (cJSON_IsObject(payload)) {
			const cJSON *const lib = cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "library");
			tracks = cJSON_IsObject(lib) ? cJSON_GetObjectItemCaseSensitive((cJSON *)lib, "tracks")
										 : cJSON_GetObjectItemCaseSensitive((cJSON *)payload, "tracks");
		}
	}
	if (!cJSON_IsArray(tracks)) {
		if (err && err_cap) {
			const int shown = body.len < 200 ? (int)body.len : 200;
			snprintf(err, err_cap, "дизлайки: неожиданный ответ: %.*s", shown,
				body.data ? (const char *)body.data : "");
		}
		ym_buffer_free(&body);
		cJSON_Delete(root);
		return -1;
	}
	ym_buffer_free(&body);

	const int total = cJSON_GetArraySize(tracks);
	ids_out->total = total;
	ids_out->valid = 1;
	const cJSON *item = NULL;
	cJSON_ArrayForEach(item, (cJSON *)tracks) {
		if (ids_out->count >= YM_MAX_LIKED_IDS)
			break;
		const cJSON *const tr = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "track");
		const cJSON *const src = cJSON_IsObject(tr) ? tr : item;
		char tid[24] = { 0 };
		json_str(src, "id", tid, sizeof tid);
		if (tid[0])
			snprintf(ids_out->ids[ids_out->count++], sizeof ids_out->ids[0], "%s", tid);
	}
	xsdk_log_write("ym360: disliked tracks loaded %d/%d", ids_out->count, total);
	cJSON_Delete(root);
	return 0;
}

int ym_track_set_disliked(const char *token, const char *track_id, const char *album_id, int disliked, char *err,
	size_t err_cap)
{
	if (!track_id || !track_id[0]) {
		if (err && err_cap)
			snprintf(err, err_cap, "трек: пустой id");
		return -1;
	}
	char uid[32] = { 0 };
	if (resolve_uid(token, uid, sizeof uid, err, err_cap) != 0)
		return -1;

	YmBuffer body = { 0 };
	char url[192];
	snprintf(url, sizeof url, "%s/users/%s/dislikes/tracks/%s", API_BASE, uid,
		disliked ? "add-multiple" : "remove");
	char form[96];
	if (album_id && album_id[0])
		snprintf(form, sizeof form, "track-ids=%s%%3A%s", track_id, album_id);
	else
		snprintf(form, sizeof form, "track-ids=%s", track_id);
	const int hrc = ym_http_post_form_auth(url, form, token, &body);
	const int shown = body.len < 160 ? (int)body.len : 160;
	xsdk_log_write("ym360: track_set_disliked id=%s disliked=%d rc=%d http=%d body=%.*s", track_id, disliked, hrc,
		body.http_code, shown, body.data ? (const char *)body.data : "");
	if (hrc != 0 || body.http_code < 200 || body.http_code >= 300) {
		set_err(err, err_cap, disliked ? "дизлайк трека" : "снятие дизлайка", &body);
		ym_buffer_free(&body);
		return -1;
	}
	if (body.data && body.len > 0) {
		cJSON *const root = cJSON_Parse((const char *)body.data);
		if (root) {
			const cJSON *const jerr = cJSON_GetObjectItemCaseSensitive(root, "error");
			const int has_err = jerr != NULL && !cJSON_IsNull(jerr);
			cJSON_Delete(root);
			if (has_err) {
				if (err && err_cap)
					snprintf(err, err_cap, "трек: сервер отклонил запрос: %.*s", shown,
						(const char *)body.data);
				ym_buffer_free(&body);
				return -1;
			}
		}
	}
	ym_buffer_free(&body);
	return 0;
}

void ym_cover_url(const char *cover_uri, const char *size, char *out, size_t cap)
{
	out[0] = '\0';
	if (!cover_uri || !cover_uri[0])
		return;
	char with_size[320];
	const char *const mark = strstr(cover_uri, "%%");
	if (mark)
		snprintf(with_size, sizeof with_size, "%.*s%s%s", (int)(mark - cover_uri), cover_uri, size, mark + 2);
	else
		snprintf(with_size, sizeof with_size, "%s", cover_uri);
	if (strncmp(with_size, "https://", 8) == 0 || strncmp(with_size, "http://", 7) == 0)
		snprintf(out, cap, "%s", with_size);
	else if (strncmp(with_size, "//", 2) == 0)
		snprintf(out, cap, "https:%s", with_size);
	else
		snprintf(out, cap, "https://%s", with_size);
}

static uint32_t lyrics_pool_push(YmLyrics *out, const char *s, size_t len)
{
	if (len + 1u > sizeof out->pool - out->pool_len)
		return UINT32_MAX;
	const uint32_t off = (uint32_t)out->pool_len;
	if (len > 0)
		memcpy(out->pool + out->pool_len, s, len);
	out->pool[out->pool_len + len] = '\0';
	out->pool_len += len + 1u;
	return off;
}

static size_t lyrics_strip_inline_tags(const char *s, size_t len, char *dst, size_t cap)
{
	size_t o = 0;
	for (size_t i = 0; i < len && o + 1u < cap;) {
		// Drop enhanced-LRC inline word timestamps such as <01:23.45>.
		if (s[i] == '<' && i + 5 < len && s[i + 1] >= '0' && s[i + 1] <= '9') {
			size_t j = i + 1;
			while (j < len && j - i <= 12 &&
				((s[j] >= '0' && s[j] <= '9') || s[j] == ':' || s[j] == '.' || s[j] == ','))
				j++;
			if (j < len && s[j] == '>') {
				i = j + 1;
				continue;
			}
		}
		dst[o++] = s[i++];
	}
	while (o > 0 && (dst[o - 1] == ' ' || dst[o - 1] == '\t' || dst[o - 1] == '\r'))
		o--;
	dst[o] = '\0';
	return o;
}

static int parse_lrc_stamp(const char *p, const char *end, int32_t *ms_out, const char **next_out)
{
	if (p >= end || *p != '[')
		return 0;
	p++;
	if (p >= end || *p < '0' || *p > '9')
		return 0;
	int mins = 0;
	int mdigits = 0;
	while (p < end && *p >= '0' && *p <= '9' && mdigits < 4) {
		mins = mins * 10 + (*p - '0');
		p++;
		mdigits++;
	}
	if (p >= end || *p != ':')
		return 0;
	p++;
	if (p >= end || *p < '0' || *p > '9')
		return 0;
	int secs = 0;
	int sdigits = 0;
	while (p < end && *p >= '0' && *p <= '9' && sdigits < 2) {
		secs = secs * 10 + (*p - '0');
		p++;
		sdigits++;
	}
	if (secs > 59)
		return 0;
	int frac_ms = 0;
	if (p < end && (*p == '.' || *p == ',')) {
		p++;
		int scale = 100;
		while (p < end && *p >= '0' && *p <= '9') {
			if (scale >= 1) {
				frac_ms += (*p - '0') * scale;
				scale /= 10;
			}
			p++;
		}
	}
	if (p >= end || *p != ']')
		return 0;
	*ms_out = (int32_t)mins * 60000 + (int32_t)secs * 1000 + (int32_t)frac_ms;
	*next_out = p + 1;
	return 1;
}

static void lyrics_parse_lrc(const char *text, YmLyrics *out)
{
	memset(out, 0, sizeof *out);
	if (!text)
		return;
	if ((unsigned char)text[0] == 0xEFu && (unsigned char)text[1] == 0xBBu && (unsigned char)text[2] == 0xBFu)
		text += 3;

	int32_t offset_ms = 0;
	char cleaned[512];
	const char *p = text;
	while (*p) {
		const char *nl = strchr(p, '\n');
		const char *end = nl ? nl : p + strlen(p);
		const char *cur = p;
		p = nl ? nl + 1 : end;

		while (cur < end && (*cur == ' ' || *cur == '\t'))
			cur++;
		while (end > cur && (end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t'))
			end--;
		if (cur >= end)
			continue;

		// Optional LRC global timing offset tag: [offset:+/-ms].
		if ((size_t)(end - cur) >= 9 && strncmp(cur, "[offset:", 8) == 0 && end[-1] == ']') {
			char num[24];
			const size_t nlen = (size_t)(end - 1 - (cur + 8));
			if (nlen > 0 && nlen < sizeof num) {
				memcpy(num, cur + 8, nlen);
				num[nlen] = '\0';
				offset_ms = (int32_t)strtol(num, NULL, 10);
			}
			continue;
		}

		int32_t stamps[16];
		int nstamps = 0;
		while (cur < end && *cur == '[' && nstamps < 16) {
			const char *after = NULL;
			int32_t tms = 0;
			if (!parse_lrc_stamp(cur, end, &tms, &after))
				break;
			stamps[nstamps++] = tms;
			cur = after;
		}
		if (nstamps == 0)
			continue; // skip [ar:...], [ti:...], or untimed comments

		while (cur < end && (*cur == ' ' || *cur == '\t'))
			cur++;
		const size_t clen = lyrics_strip_inline_tags(cur, (size_t)(end - cur), cleaned, sizeof cleaned);
		if (clen == 0)
			continue;
		const char *trimmed = cleaned;
		while (*trimmed == ' ' || *trimmed == '\t')
			trimmed++;
		const size_t tlen = strlen(trimmed);
		if (tlen == 0)
			continue;

		const uint32_t off = lyrics_pool_push(out, trimmed, tlen);
		if (off == UINT32_MAX)
			break;
		for (int i = 0; i < nstamps && out->line_count < YM_MAX_LYRIC_LINES; i++) {
			int32_t adj = stamps[i] - offset_ms;
			if (adj < 0)
				adj = 0;
			out->lines[out->line_count++] = (YmLyricLine){ adj, off };
		}
	}

	// Stable insertion sort so repeated-chorus multi-tag lines appear in playback order.
	for (int i = 1; i < out->line_count; i++) {
		const YmLyricLine key = out->lines[i];
		int j = i - 1;
		while (j >= 0 && out->lines[j].time_ms > key.time_ms) {
			out->lines[j + 1] = out->lines[j];
			j--;
		}
		out->lines[j + 1] = key;
	}
	out->synced = out->line_count > 0 ? 1 : 0;
}

static void lyrics_parse_plain(const char *text, YmLyrics *out)
{
	memset(out, 0, sizeof *out);
	if (!text)
		return;
	if ((unsigned char)text[0] == 0xEFu && (unsigned char)text[1] == 0xBBu && (unsigned char)text[2] == 0xBFu)
		text += 3;

	int prev_blank = 1; // drop leading blank lines
	const char *p = text;
	while (*p && out->line_count < YM_MAX_LYRIC_LINES) {
		const char *nl = strchr(p, '\n');
		const char *end = nl ? nl : p + strlen(p);
		const char *cur = p;
		p = nl ? nl + 1 : end;

		while (end > cur && (end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t'))
			end--;
		while (cur < end && (*cur == ' ' || *cur == '\t'))
			cur++;
		const size_t len = (size_t)(end - cur);
		if (len == 0) {
			if (prev_blank)
				continue;
			prev_blank = 1;
		} else {
			prev_blank = 0;
		}
		const uint32_t off = lyrics_pool_push(out, cur, len);
		if (off == UINT32_MAX)
			break;
		out->lines[out->line_count++] = (YmLyricLine){ -1, off };
	}
	while (out->line_count > 0 && out->pool[out->lines[out->line_count - 1].offset] == '\0')
		out->line_count--;
	out->synced = 0;
}

static int lyrics_fill_from_lrclib_item(const cJSON *item, YmLyrics *out)
{
	if (!cJSON_IsObject(item))
		return 0;
	if (json_bool(item, "instrumental", 0)) {
		memset(out, 0, sizeof *out);
		out->instrumental = 1;
		snprintf(out->source, sizeof out->source, "LRCLIB");
		return 1;
	}
	const cJSON *synced = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "syncedLyrics");
	if (cJSON_IsString(synced) && synced->valuestring && synced->valuestring[0]) {
		lyrics_parse_lrc(synced->valuestring, out);
		if (out->line_count > 0) {
			snprintf(out->source, sizeof out->source, "LRCLIB");
			return 1;
		}
	}
	const cJSON *plain = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "plainLyrics");
	if (cJSON_IsString(plain) && plain->valuestring && plain->valuestring[0]) {
		lyrics_parse_plain(plain->valuestring, out);
		if (out->line_count > 0) {
			snprintf(out->source, sizeof out->source, "LRCLIB");
			return 1;
		}
	}
	return 0;
}

static int lyrics_sleep_cancelable(int ms, YmProgress *progress)
{
	while (ms > 0) {
		if (progress && progress->cancel)
			return -1;
		const int step = ms > 50 ? 50 : ms;
		struct timespec ts = { 0, (long)step * 1000000L };
		nanosleep(&ts, NULL);
		ms -= step;
	}
	return (progress && progress->cancel) ? -1 : 0;
}

// Retries transient transport errors and 408/429/5xx responses up to max_attempts times.
// Returns 0 when an HTTP status code was received (even 404 or final 5xx), -1 on cancel or transport failure.
static int lyrics_http_retry(const char *url, const char *token, YmBuffer *body, YmProgress *progress, long timeout_s,
	int max_attempts)
{
	int rc = -1;
	for (int attempt = 1; attempt <= max_attempts; attempt++) {
		if (progress && progress->cancel)
			return -1;
		if (progress) {
			progress->attempt = attempt;
			progress->max_attempts = max_attempts;
		}
		rc = ym_http_download_timeout(url, token, body, progress, timeout_s);
		if (progress && progress->cancel)
			return -1;
		const int code = body->http_code;
		const int definitive = rc == 0 && code > 0 && code < 500 && code != 408 && code != 429;
		if (definitive)
			return 0;
		xsdk_log_write("ym360: lyrics attempt %d/%d failed (rc=%d HTTP=%d err='%s')", attempt, max_attempts, rc, code,
			body->error);
		if (attempt < max_attempts && lyrics_sleep_cancelable(350, progress) != 0)
			return -1;
	}
	return rc;
}

// Copies a cleaned track title/artist fragment (drops parenthetical "(feat. ...)" / "[...]" and extra ", " artists).
static void lyrics_clean_token(const char *in, int first_artist_only, char *out, size_t cap)
{
	size_t o = 0;
	for (size_t i = 0; in && in[i] && o + 1u < cap; i++) {
		const char c = in[i];
		if (c == '(' || c == '[')
			break;
		if (first_artist_only && (c == ',' || c == '&'))
			break;
		out[o++] = c;
	}
	while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '-'))
		o--;
	out[o] = '\0';
}

static int lyrics_pick_best_search(const cJSON *root, int dur_s, YmLyrics *out)
{
	if (!cJSON_IsArray(root))
		return 0;
	const cJSON *best = NULL;
	int best_score = -10000;
	const cJSON *item = NULL;
	cJSON_ArrayForEach(item, root)
	{
		if (!cJSON_IsObject(item))
			continue;
		const cJSON *sy = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "syncedLyrics");
		const cJSON *pl = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "plainLyrics");
		const int has_sy = cJSON_IsString(sy) && sy->valuestring && sy->valuestring[0];
		const int has_pl = cJSON_IsString(pl) && pl->valuestring && pl->valuestring[0];
		const int inst = json_bool(item, "instrumental", 0);
		if (!has_sy && !has_pl && !inst)
			continue;
		int score = has_sy ? 100 : (has_pl ? 10 : 1);
		if (dur_s > 0) {
			const int cd = json_int(item, "duration", 0);
			if (cd > 0) {
				int diff = cd - dur_s;
				if (diff < 0)
					diff = -diff;
				if (diff > 20)
					continue;
				score -= diff;
				if (diff <= 3)
					score += 20;
			}
		}
		if (score > best_score) {
			best_score = score;
			best = item;
		}
	}
	return best ? lyrics_fill_from_lrclib_item(best, out) : 0;
}

static int lyrics_try_lrclib_search(const char *url, int dur_s, YmLyrics *out, YmProgress *progress,
	int *any_http_answer, int *unreachable, char *err, size_t err_cap)
{
	YmBuffer body = { 0 };
	const int rc = lyrics_http_retry(url, NULL, &body, progress, 9, 3);
	if (progress && progress->cancel) {
		ym_buffer_free(&body);
		return -1;
	}
	int found = 0;
	if (rc == 0 && body.http_code > 0 && body.http_code < 500 && body.http_code != 408 && body.http_code != 429) {
		*any_http_answer = 1;
		if (body.http_code == 200) {
			cJSON *root = parse_body(&body, NULL, 0, "lrclib/search");
			if (root) {
				found = lyrics_pick_best_search(root, dur_s, out);
				cJSON_Delete(root);
			}
		}
	} else {
		*unreachable = 1;
		set_err(err, err_cap, "lrclib", &body);
	}
	ym_buffer_free(&body);
	return found;
}

int ym_track_lyrics(const char *token, const YmTrack *track, YmLyrics *out, YmProgress *progress, char *err,
	size_t err_cap)
{
	memset(out, 0, sizeof *out);
	if (err && err_cap)
		err[0] = '\0';
	if (!track || (!track->title[0] && !track->id[0]))
		return 0;

	int any_http_answer = 0;
	int lrclib_unreachable = 0;
	char enc_artist[580] = { 0 };
	char enc_title[580] = { 0 };
	char url[1400] = { 0 };

	// 1) LRCLIB exact match (3 attempts on transient errors; never sends Yandex OAuth token).
	if (track->title[0] && track->artist[0]) {
		url_encode(track->artist, enc_artist, sizeof enc_artist);
		url_encode(track->title, enc_title, sizeof enc_title);
		const int dur_s = track->duration_ms >= 1000 ? (track->duration_ms + 500) / 1000 : 0;
		int n = 0;
		if (dur_s > 0) {
			n = snprintf(url, sizeof url, "https://lrclib.net/api/get?artist_name=%s&track_name=%s&duration=%d",
				enc_artist, enc_title, dur_s);
		} else {
			n = snprintf(url, sizeof url, "https://lrclib.net/api/get?artist_name=%s&track_name=%s", enc_artist,
				enc_title);
		}
		if (n > 0 && (size_t)n < sizeof url) {
			YmBuffer body = { 0 };
			const int rc = lyrics_http_retry(url, NULL, &body, progress, 9, 3);
			if (progress && progress->cancel) {
				ym_buffer_free(&body);
				return -1;
			}
			if (rc == 0 && body.http_code > 0 && body.http_code < 500 && body.http_code != 408 &&
				body.http_code != 429) {
				any_http_answer = 1;
				if (body.http_code == 200) {
					cJSON *root = parse_body(&body, NULL, 0, "lrclib/get");
					if (root) {
						const int found = lyrics_fill_from_lrclib_item(root, out);
						cJSON_Delete(root);
						if (found) {
							ym_buffer_free(&body);
							return 1;
						}
					}
				}
			} else {
				lrclib_unreachable = 1;
				set_err(err, err_cap, "lrclib", &body);
			}
			ym_buffer_free(&body);
		}

		// 2) LRCLIB fuzzy search fallback when /api/get returned 404 (e.g. slight duration/tag mismatch).
		if (!lrclib_unreachable && (!progress || !progress->cancel)) {
			n = snprintf(url, sizeof url, "https://lrclib.net/api/search?track_name=%s&artist_name=%s", enc_title,
				enc_artist);
			if (n > 0 && (size_t)n < sizeof url) {
				const int found = lyrics_try_lrclib_search(
					url, dur_s, out, progress, &any_http_answer, &lrclib_unreachable, err, err_cap);
				if (found != 0)
					return found;
			}
		}

		// 3) Simplified LRCLIB query (strips "(feat. ...)" and extra comma-separated artists).
		if (!lrclib_unreachable && (!progress || !progress->cancel)) {
			char ct[192];
			char ca[192];
			char qraw[400];
			lyrics_clean_token(track->title, 0, ct, sizeof ct);
			lyrics_clean_token(track->artist, 1, ca, sizeof ca);
			if (ct[0] && ca[0] && (strcmp(ct, track->title) != 0 || strcmp(ca, track->artist) != 0)) {
				snprintf(qraw, sizeof qraw, "%s %s", ct, ca);
				url_encode(qraw, enc_title, sizeof enc_title);
				n = snprintf(url, sizeof url, "https://lrclib.net/api/search?q=%s", enc_title);
				if (n > 0 && (size_t)n < sizeof url) {
					const int found = lyrics_try_lrclib_search(
						url, dur_s, out, progress, &any_http_answer, &lrclib_unreachable, err, err_cap);
					if (found != 0)
						return found;
				}
			}
		}
	}

	// 4) Fallback: Yandex Music unsigned /tracks/{id}/supplement (plain lyrics only).
	if (token && token[0] && track->id[0] && (!progress || !progress->cancel)) {
		char plain_id[24];
		size_t il = 0;
		while (track->id[il] && track->id[il] != ':' && il + 1u < sizeof plain_id) {
			plain_id[il] = track->id[il];
			il++;
		}
		plain_id[il] = '\0';
		if (plain_id[0]) {
			snprintf(url, sizeof url, "%s/tracks/%s/supplement", API_BASE, plain_id);
			YmBuffer body = { 0 };
			const int rc = lyrics_http_retry(url, token, &body, progress, 8, 2);
			if (progress && progress->cancel) {
				ym_buffer_free(&body);
				return -1;
			}
			if (rc == 0 && body.http_code > 0 && body.http_code < 500) {
				any_http_answer = 1;
				if (body.http_code == 200) {
					cJSON *root = parse_body(&body, NULL, 0, "supplement");
					if (root) {
						const cJSON *res = payload_of(root);
						const cJSON *lyr = cJSON_GetObjectItemCaseSensitive((cJSON *)res, "lyrics");
						if (cJSON_IsObject(lyr)) {
							const cJSON *full = cJSON_GetObjectItemCaseSensitive((cJSON *)lyr, "fullLyrics");
							const cJSON *short_l = cJSON_GetObjectItemCaseSensitive((cJSON *)lyr, "lyrics");
							const char *txt = NULL;
							if (cJSON_IsString(full) && full->valuestring && full->valuestring[0])
								txt = full->valuestring;
							else if (cJSON_IsString(short_l) && short_l->valuestring && short_l->valuestring[0])
								txt = short_l->valuestring;
							if (txt) {
								lyrics_parse_plain(txt, out);
								if (out->line_count > 0) {
									snprintf(out->source, sizeof out->source, "Яндекс");
									cJSON_Delete(root);
									ym_buffer_free(&body);
									return 1;
								}
							}
						}
						cJSON_Delete(root);
					}
				}
			} else {
				set_err(err, err_cap, "supplement", &body);
			}
			ym_buffer_free(&body);
		}
	}

	if (!any_http_answer && err && err[0])
		return -1;
	return 0;
}

int ym_lyrics_search(const char *query, YmLyricSearch *out, YmProgress *progress, char *err, size_t err_cap)
{
	memset(out, 0, sizeof *out);
	if (err && err_cap)
		err[0] = '\0';
	if (!query || !query[0])
		return 0;

	char enc[768];
	char url[900];
	url_encode(query, enc, sizeof enc);
	const int n = snprintf(url, sizeof url, "https://lrclib.net/api/search?q=%s", enc);
	if (n <= 0 || (size_t)n >= sizeof url) {
		if (err && err_cap)
			snprintf(err, err_cap, "запрос слишком длинный");
		return -1;
	}

	YmBuffer body = { 0 };
	const int rc = lyrics_http_retry(url, NULL, &body, progress, 10, 3);
	if (progress && progress->cancel) {
		ym_buffer_free(&body);
		return -1;
	}
	if (rc != 0 || body.http_code <= 0 || body.http_code >= 500 || body.http_code == 408 || body.http_code == 429) {
		set_err(err, err_cap, "lrclib/search", &body);
		ym_buffer_free(&body);
		return -1;
	}
	if (body.http_code == 200) {
		cJSON *root = parse_body(&body, err, err_cap, "lrclib/search");
		if (cJSON_IsArray(root)) {
			const cJSON *item = NULL;
			cJSON_ArrayForEach(item, root)
			{
				if (out->count >= YM_MAX_LYRIC_HITS)
					break;
				if (!cJSON_IsObject(item))
					continue;
				const int id = json_int(item, "id", 0);
				if (id <= 0)
					continue;
				const cJSON *sy = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "syncedLyrics");
				const cJSON *pl = cJSON_GetObjectItemCaseSensitive((cJSON *)item, "plainLyrics");
				const int has_sy = cJSON_IsString(sy) && sy->valuestring && sy->valuestring[0];
				const int has_pl = cJSON_IsString(pl) && pl->valuestring && pl->valuestring[0];
				const int inst = json_bool(item, "instrumental", 0);
				if (!has_sy && !has_pl && !inst)
					continue;
				YmLyricHit *const h = &out->items[out->count++];
				memset(h, 0, sizeof *h);
				h->id = id;
				json_str2(item, "trackName", "name", h->title, sizeof h->title);
				json_str(item, "artistName", h->artist, sizeof h->artist);
				json_str(item, "albumName", h->album, sizeof h->album);
				h->duration_s = json_int(item, "duration", 0);
				h->has_synced = has_sy;
				h->has_plain = has_pl;
				h->instrumental = inst;
			}
		}
		cJSON_Delete(root);
	}
	ym_buffer_free(&body);
	return out->count;
}

int ym_lyrics_get_by_id(int id, YmLyrics *out, YmProgress *progress, char *err, size_t err_cap)
{
	memset(out, 0, sizeof *out);
	if (err && err_cap)
		err[0] = '\0';
	if (id <= 0)
		return 0;

	char url[96];
	snprintf(url, sizeof url, "https://lrclib.net/api/get/%d", id);
	YmBuffer body = { 0 };
	const int rc = lyrics_http_retry(url, NULL, &body, progress, 10, 3);
	if (progress && progress->cancel) {
		ym_buffer_free(&body);
		return -1;
	}
	if (rc != 0 || body.http_code <= 0 || body.http_code >= 500 || body.http_code == 408 || body.http_code == 429) {
		set_err(err, err_cap, "lrclib/get", &body);
		ym_buffer_free(&body);
		return -1;
	}
	int found = 0;
	if (body.http_code == 200) {
		cJSON *root = parse_body(&body, err, err_cap, "lrclib/get");
		if (root) {
			found = lyrics_fill_from_lrclib_item(root, out);
			cJSON_Delete(root);
		}
	}
	ym_buffer_free(&body);
	return found;
}
