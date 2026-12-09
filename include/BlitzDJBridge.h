#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef struct blitzdj_handle blitzdj_handle;

blitzdj_handle* blitzdj_create(const char* client_id, const char* redirect_uri, const char* session_path);
void blitzdj_destroy(blitzdj_handle* handle);

const char* blitzdj_version(void);

char* blitzdj_authorization_url(blitzdj_handle* handle);
int blitzdj_handle_redirect(blitzdj_handle* handle, const char* redirect_url);
int blitzdj_is_authenticated(blitzdj_handle* handle);
void blitzdj_logout(blitzdj_handle* handle);

int blitzdj_play(blitzdj_handle* handle);
int blitzdj_pause(blitzdj_handle* handle);
int blitzdj_next(blitzdj_handle* handle);
int blitzdj_previous(blitzdj_handle* handle);
int blitzdj_set_volume(blitzdj_handle* handle, int volume);
int blitzdj_seek(blitzdj_handle* handle, int position_ms);
int blitzdj_set_shuffle(blitzdj_handle* handle, int enabled);
int blitzdj_set_repeat(blitzdj_handle* handle, const char* mode);

char* blitzdj_playback_json(blitzdj_handle* handle);
char* blitzdj_devices_json(blitzdj_handle* handle);
char* blitzdj_queue_json(blitzdj_handle* handle, int limit);
char* blitzdj_search_json(blitzdj_handle* handle, const char* query, int limit);
char* blitzdj_recommend_json(blitzdj_handle* handle, const char* query, int count);

int blitzdj_play_track(blitzdj_handle* handle, const char* track_uri);
int blitzdj_queue_track(blitzdj_handle* handle, const char* track_uri);
int blitzdj_transfer_playback(blitzdj_handle* handle, const char* device_id);

int blitzdj_start_auto_dj(blitzdj_handle* handle);
void blitzdj_stop_auto_dj(blitzdj_handle* handle);
int blitzdj_is_auto_dj_running(blitzdj_handle* handle);
void blitzdj_set_search_query(blitzdj_handle* handle, const char* query);
char* blitzdj_search_query(blitzdj_handle* handle);
int blitzdj_queue_recommendations(blitzdj_handle* handle, int count);
void blitzdj_add_favorite_artist(blitzdj_handle* handle, const char* artist);
void blitzdj_add_favorite_track(blitzdj_handle* handle, const char* track_id);

int blitzdj_set_source(blitzdj_handle* handle, const char* source);
char* blitzdj_source(blitzdj_handle* handle);
int blitzdj_is_ready(blitzdj_handle* handle);

int blitzdj_local_scan(blitzdj_handle* handle, const char* folder);
int blitzdj_local_set_library_json(blitzdj_handle* handle, const char* tracks_json);
char* blitzdj_local_library_json(blitzdj_handle* handle, int limit);
int blitzdj_local_track_count(blitzdj_handle* handle);
void blitzdj_set_crossfade(blitzdj_handle* handle, int milliseconds);
int blitzdj_crossfade(blitzdj_handle* handle);

void blitzdj_set_announcements(blitzdj_handle* handle, int enabled);
int blitzdj_announcements_enabled(blitzdj_handle* handle);
void blitzdj_set_announcement_frequency(blitzdj_handle* handle, int every_tracks);
int blitzdj_announcement_frequency(blitzdj_handle* handle);
void blitzdj_set_announcement_language(blitzdj_handle* handle, const char* language);
char* blitzdj_voice_status_json(blitzdj_handle* handle);
int blitzdj_preview_voice(blitzdj_handle* handle);
void blitzdj_set_normalize(blitzdj_handle* handle, int enabled);
int blitzdj_normalize_enabled(blitzdj_handle* handle);
void blitzdj_set_target_loudness(blitzdj_handle* handle, double lufs);
double blitzdj_target_loudness(blitzdj_handle* handle);

char* blitzdj_last_error(blitzdj_handle* handle);
void blitzdj_free_string(char* value);

#ifdef __cplusplus
}
#endif
