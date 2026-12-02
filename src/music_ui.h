#ifndef MUSIC_UI_H
#define MUSIC_UI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MUSIC_UI_W 840
#define MUSIC_UI_H 1140

enum MusicAction {
    MUSIC_ACT_NONE = 0,
    MUSIC_ACT_PREV = 1,
    MUSIC_ACT_PLAYPAUSE = 2,
    MUSIC_ACT_NEXT = 3,
    MUSIC_ACT_LYRICS = 4,
    MUSIC_ACT_QUEUE = 5
};

typedef void (*MusicRedrawNotifyCb)(void);

int  music_ui_init(const char *device_name, MusicRedrawNotifyCb on_redraw);
int  music_ui_set_metadata(const char *title, const char *artist, const char *album);
void music_ui_set_coverart(const uint8_t *img_bytes, int len);
void music_ui_set_progress(uint32_t start, uint32_t curr, uint32_t end);
void music_ui_set_lyrics_offset_ms(int offset_ms);
void music_ui_set_playing_state(int is_playing, int force_now);
void music_ui_toggle_play_optimistic(void);
int  music_ui_recommended_tick_ms(void);
int  music_ui_on_mouse_move(float vx, float vy);
int  music_ui_on_click(float vx, float vy);
void music_ui_on_scroll(int wheel_delta);
void music_ui_toggle_lyrics(void);
void music_ui_toggle_queue(void);
void music_ui_clear(void);
int  music_ui_render_bgra(uint8_t *dst_bgra, int w, int h);
void music_ui_destroy(void);

#ifdef __cplusplus
}
#endif

#endif