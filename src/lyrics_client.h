#ifndef LYRICS_CLIENT_H
#define LYRICS_CLIENT_H

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*LyricsReadyCb)(int generation, int is_synced, const char *raw_text);

void lyrics_fetch_async(int generation, const char *title, const char *artist, const char *album, LyricsReadyCb cb);

#ifdef __cplusplus
}
#endif

#endif