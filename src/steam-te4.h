/*
 * T-Engine4 Turbo - Dynamic Runtime Bridge for game-shipped te4-steam.dll
 * GPL v3.0 — Contains zero Valve Steamworks SDK code; dynamically resolves
 * C ABI exports from te4-steam.dll at runtime when present in a Steam install.
 */
#ifndef _STEAM_TE4_H_
#define _STEAM_TE4_H_

#include "types.h"

extern bool te4_steam_init(void);
extern void te4_steam_callbacks(void);
extern void te4_steam_shutdown(void);
extern bool te4_steam_isinit(void);
extern void steam_write_save(const char *zipname);

#endif
