#ifndef VIDEO_D3D11_H
#define VIDEO_D3D11_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int  video_init(const char *window_title);
void video_feed_h264(const uint8_t *data, int len);
void video_flush_decoder(void);
void video_on_disconnect(void);
void video_destroy(void);

#ifdef __cplusplus
}
#endif

#endif