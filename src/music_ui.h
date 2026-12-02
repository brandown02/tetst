#ifndef MUSIC_UI_H
#define MUSIC_UI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MUSIC_UI_W 840
#define MUSIC_UI_H 1040

int  music_ui_init(const char *device_name);
void music_ui_set_metadata(const char *title, const char *artist, const char *album);
void music_ui_set_coverart(const uint8_t *img_bytes, int len);
void music_ui_set_progress(uint32_t start, uint32_t curr, uint32_t end);
void music_ui_clear(void);
int  music_ui_render_bgra(uint8_t *dst_bgra, int w, int h);
void music_ui_destroy(void);

#ifdef __cplusplus
}
#endif

#endif