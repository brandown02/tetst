#define _WIN32_WINNT 0x0600
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "config.h"

static FILETIME g_last_mtime = {0, 0};

static int get_file_mtime(const char *path, FILETIME *out) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) return 0;
    *out = fad.ftLastWriteTime;
    return 1;
}

static char *trim_inplace(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) s[--len] = '\0';
    return s;
}

static void str_tolower(char *s) {
    for (; *s; s++) *s = (char)tolower((unsigned char)*s);
}

extern "C" void config_defaults(AirPlayConfig *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    snprintf(cfg->preset, sizeof(cfg->preset), "high");
    cfg->width = 0;
    cfg->height = 0;
    cfg->fps = 60;
    cfg->vsync = 0;
    cfg->audio_buffer_ms = 100;
    cfg->lock_aspect = 1;
    cfg->lyrics_offset_ms = 1250;
}

extern "C" void config_init_path(const char *custom_path, char *out_path, int out_cap) {
    if (custom_path && custom_path[0] != '\0') {
        snprintf(out_path, (size_t)out_cap, "%s", custom_path);
        return;
    }
    char exe[MAX_PATH] = {0};
    DWORD n = GetModuleFileNameA(NULL, exe, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        char *slash = strrchr(exe, '\\');
        if (slash) *(slash + 1) = '\0';
        snprintf(out_path, (size_t)out_cap, "%sairplay.cfg", exe);
    } else {
        snprintf(out_path, (size_t)out_cap, "airplay.cfg");
    }
}

static void clamp_config(AirPlayConfig *cfg) {
    str_tolower(cfg->preset);
    if (strcmp(cfg->preset, "low") != 0 &&
        strcmp(cfg->preset, "balanced") != 0 &&
        strcmp(cfg->preset, "high") != 0 &&
        strcmp(cfg->preset, "ultra") != 0) {
        snprintf(cfg->preset, sizeof(cfg->preset), "high");
    }
    if (cfg->width < 0 || cfg->width > 7680) cfg->width = 0;
    if (cfg->height < 0 || cfg->height > 4320) cfg->height = 0;
    if (cfg->fps < 24) cfg->fps = 30;
    if (cfg->fps > 60) cfg->fps = 60;
    cfg->vsync = cfg->vsync ? 1 : 0;
    if (cfg->audio_buffer_ms < 25) cfg->audio_buffer_ms = 25;
    if (cfg->audio_buffer_ms > 250) cfg->audio_buffer_ms = 250;
    cfg->lock_aspect = cfg->lock_aspect ? 1 : 0;
    if (cfg->lyrics_offset_ms < -5000) cfg->lyrics_offset_ms = -5000;
    if (cfg->lyrics_offset_ms > 5000) cfg->lyrics_offset_ms = 5000;
}

static int parse_config_file(const char *path, AirPlayConfig *cfg) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;

    config_defaults(cfg);
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *p = trim_inplace(line);
        if (p[0] == '\0' || p[0] == '#' || p[0] == ';') continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = trim_inplace(p);
        char *val = trim_inplace(eq + 1);
        str_tolower(key);

        if (strcmp(key, "preset") == 0) {
            snprintf(cfg->preset, sizeof(cfg->preset), "%s", val);
        } else if (strcmp(key, "width") == 0) {
            cfg->width = atoi(val);
        } else if (strcmp(key, "height") == 0) {
            cfg->height = atoi(val);
        } else if (strcmp(key, "fps") == 0) {
            cfg->fps = atoi(val);
        } else if (strcmp(key, "vsync") == 0) {
            cfg->vsync = atoi(val);
        } else if (strcmp(key, "audio_buffer_ms") == 0) {
            cfg->audio_buffer_ms = atoi(val);
        } else if (strcmp(key, "lock_aspect") == 0) {
            cfg->lock_aspect = atoi(val);
        } else if (strcmp(key, "lyrics_offset_ms") == 0) {
            cfg->lyrics_offset_ms = atoi(val);
        }
    }
    fclose(f);
    clamp_config(cfg);
    return 1;
}

extern "C" int config_save(const char *path, const AirPlayConfig *cfg) {
    AirPlayConfig c = *cfg;
    clamp_config(&c);

    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    fprintf(f,
        "# Configuracion de AirPlay (se recarga automaticamente sin reiniciar)\r\n"
        "# preset: low (720p), balanced (1080p), high (1440p), ultra (4K)\r\n"
        "# width/height: deja en 0 para usar el preset, o pone valores manuales\r\n"
        "# Cambios de preset/width/height/fps se aplican al reconectar Duplicar pantalla\r\n"
        "# Cambios de vsync/audio_buffer_ms/lock_aspect/lyrics_offset_ms se aplican al instante\r\n"
        "preset=%s\r\n"
        "width=%d\r\n"
        "height=%d\r\n"
        "fps=%d\r\n"
        "vsync=%d\r\n"
        "audio_buffer_ms=%d\r\n"
        "lock_aspect=%d\r\n"
        "lyrics_offset_ms=%d\r\n",
        c.preset, c.width, c.height, c.fps, c.vsync, c.audio_buffer_ms, c.lock_aspect, c.lyrics_offset_ms
    );
    fclose(f);
    get_file_mtime(path, &g_last_mtime);
    return 1;
}

extern "C" int config_load_or_create(const char *path, AirPlayConfig *cfg) {
    config_defaults(cfg);
    if (parse_config_file(path, cfg)) {
        get_file_mtime(path, &g_last_mtime);
        return 1;
    }
    config_save(path, cfg);
    return 1;
}

extern "C" int config_check_reload(const char *path, AirPlayConfig *cfg) {
    FILETIME ft;
    if (!get_file_mtime(path, &ft)) return 0;
    if (ft.dwLowDateTime == g_last_mtime.dwLowDateTime &&
        ft.dwHighDateTime == g_last_mtime.dwHighDateTime) {
        return 0;
    }
    AirPlayConfig tmp;
    if (!parse_config_file(path, &tmp)) return 0;
    g_last_mtime = ft;
    *cfg = tmp;
    return 1;
}

extern "C" void config_resolve_video(const AirPlayConfig *cfg, int *out_w, int *out_h, int *out_fps) {
    int w = 2560, h = 1440;
    if (cfg->width > 0 && cfg->height > 0) {
        w = cfg->width;
        h = cfg->height;
    } else if (strcmp(cfg->preset, "low") == 0) {
        w = 1280; h = 720;
    } else if (strcmp(cfg->preset, "balanced") == 0) {
        w = 1920; h = 1080;
    } else if (strcmp(cfg->preset, "ultra") == 0) {
        w = 3840; h = 2160;
    } else {
        w = 2560; h = 1440;
    }
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    if (out_fps) *out_fps = cfg->fps;
}