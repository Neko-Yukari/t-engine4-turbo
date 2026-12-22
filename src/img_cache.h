#ifndef _TE4_IMG_CACHE_H_
#define _TE4_IMG_CACHE_H_

#include "SDL.h"

#ifdef __cplusplus
extern "C" {
#endif

void te4_img_cache_init(void);
SDL_Surface *te4_img_cache_load(const char *path);
void te4_img_cache_stop_prewarm(void);
void te4_img_cache_clear(void);
void te4_img_cache_dump_stats(void);

#ifdef __cplusplus
}
#endif

#endif
