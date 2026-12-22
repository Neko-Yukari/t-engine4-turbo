#ifndef _TE4_BC_CACHE_H_
#define _TE4_BC_CACHE_H_

#include "lua.h"

#ifdef __cplusplus
extern "C" {
#endif

void te4_bc_cache_init(void);
int te4_physfs_loadfilex(lua_State *L, const char *filename, const char *mode);
void te4_bc_cache_clear(void);
void te4_bc_cache_dump_stats(void);

#ifdef __cplusplus
}
#endif

#endif
