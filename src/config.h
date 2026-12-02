#ifndef AIRPLAY_CONFIG_H
#define AIRPLAY_CONFIG_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char preset[32];      /* low, balanced, high, ultra */
    int  width;           /* 0 = usar preset */
    int  height;          /* 0 = usar preset */
    int  fps;             /* 30 o 60 */
    int  vsync;           /* 0 = minima latencia, 1 = sin tearing */
    int  audio_buffer_ms; /* 25..250 ms (para duplicacion de pantalla) */
    int  lock_aspect;     /* 1 = bloquear proporcion al redimensionar */
    int  lyrics_offset_ms;/* adelanto de letra sincronizada en ms (ej: 1250) */
} AirPlayConfig;

void config_defaults(AirPlayConfig *cfg);
void config_init_path(const char *custom_path, char *out_path, int out_cap);
int  config_load_or_create(const char *path, AirPlayConfig *cfg);
int  config_save(const char *path, const AirPlayConfig *cfg);
int  config_check_reload(const char *path, AirPlayConfig *cfg);
void config_resolve_video(const AirPlayConfig *cfg, int *out_w, int *out_h, int *out_fps);

#ifdef __cplusplus
}
#endif

#endif