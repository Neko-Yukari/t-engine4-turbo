# Patches LuaJIT 2.1 source tree to route luaL_loadfile / require through PhysicsFS
# and disable the raw io library (matching upstream T-Engine4 security & VFS semantics).
# Usage: cmake -DLUAJIT_SRC_DIR=<path> -P patch_luajit21.cmake

if(NOT LUAJIT_SRC_DIR)
    message(FATAL_ERROR "LUAJIT_SRC_DIR not set")
endif()

# 1. Patch lj_load.c -> use PHYSFS_openRead / PHYSFS_read / PHYSFS_close + 32KB buffer
set(LJ_LOAD "${LUAJIT_SRC_DIR}/lj_load.c")
file(READ "${LJ_LOAD}" content)
string(REPLACE "\r\n" "\n" content "${content}")

if(NOT content MATCHES "PHYSFS_openRead")
    string(REPLACE
        "#include <stdio.h>\n"
        "#include <stdio.h>\n#include \"physfs.h\"\n"
        content "${content}")

    string(REPLACE
"typedef struct FileReaderCtx {
  FILE *fp;
  char buf[LUAL_BUFFERSIZE];
} FileReaderCtx;

static const char *reader_file(lua_State *L, void *ud, size_t *size)
{
  FileReaderCtx *ctx = (FileReaderCtx *)ud;
  UNUSED(L);
  if (feof(ctx->fp)) return NULL;
  *size = fread(ctx->buf, 1, sizeof(ctx->buf), ctx->fp);
  return *size > 0 ? ctx->buf : NULL;
}

LUALIB_API int luaL_loadfilex(lua_State *L, const char *filename,
\t\t\t      const char *mode)
{
  FileReaderCtx ctx;
  int status;
  const char *chunkname;
  int err = 0;
  if (filename) {
    chunkname = lua_pushfstring(L, \"@%s\", filename);
    ctx.fp = fopen(filename, \"rb\");
    if (ctx.fp == NULL) {
      L->top--;
      lua_pushfstring(L, \"cannot open %s: %s\", filename, strerror(errno));
      return LUA_ERRFILE;
    }
  } else {
    ctx.fp = stdin;
    chunkname = \"=stdin\";
  }
  status = lua_loadx(L, reader_file, &ctx, chunkname, mode);
  if (ferror(ctx.fp)) err = errno;
  if (filename) {
    fclose(ctx.fp);
    L->top--;
    copyTV(L, L->top-1, L->top);
  }
  if (err) {
    const char *fname = filename ? filename : \"stdin\";
    L->top--;
    lua_pushfstring(L, \"cannot read %s: %s\", fname, strerror(err));
    return LUA_ERRFILE;
  }
  return status;
}"
"typedef struct FileReaderCtx {
  PHYSFS_File *fp;
  char buf[32768];
} FileReaderCtx;

static const char *reader_file(lua_State *L, void *ud, size_t *size)
{
  FileReaderCtx *ctx = (FileReaderCtx *)ud;
  UNUSED(L);
  if (PHYSFS_eof(ctx->fp)) return NULL;
  *size = (size_t)PHYSFS_read(ctx->fp, ctx->buf, 1, sizeof(ctx->buf));
  return *size > 0 ? ctx->buf : NULL;
}

LUALIB_API int luaL_loadfilex(lua_State *L, const char *filename,
\t\t\t      const char *mode)
{
  FileReaderCtx ctx;
  int status;
  const char *chunkname;
  if (!filename) {
    lua_pushliteral(L, \"stdin loading not supported\");
    return LUA_ERRFILE;
  }
  ctx.fp = PHYSFS_openRead(filename);
  if (ctx.fp == NULL) {
    lua_pushfstring(L, \"cannot open %s: %s\", filename, PHYSFS_getLastError());
    return LUA_ERRFILE;
  }
  chunkname = lua_pushfstring(L, \"@%s\", filename);
  status = lua_loadx(L, reader_file, &ctx, chunkname, mode);
  PHYSFS_close(ctx.fp);
  L->top--;
  copyTV(L, L->top-1, L->top);
  return status;
}"
        content "${content}")

    if(NOT content MATCHES "PHYSFS_openRead")
        message(FATAL_ERROR "Failed to patch lj_load.c with PhysFS hooks!")
    endif()
    file(WRITE "${LJ_LOAD}" "${content}")
    message(STATUS "Patched lj_load.c for PhysFS")
endif()

# 2. Patch lib_package.c -> readable() uses PHYSFS_exists()
set(LIB_PKG "${LUAJIT_SRC_DIR}/lib_package.c")
file(READ "${LIB_PKG}" content)
string(REPLACE "\r\n" "\n" content "${content}")

if(NOT content MATCHES "PHYSFS_exists")
    string(REPLACE
        "#include \"lualib.h\"\n"
        "#include \"lualib.h\"\n#include \"physfs.h\"\n"
        content "${content}")

    # PhysFS always uses '/' as virtual path separator even on Windows
    string(REPLACE
        "#define LUA_DIRSEP\t\"\\\\\""
        "#define LUA_DIRSEP\t\"/\""
        content "${content}")
    string(REPLACE
        "searchpath(L, name, path, \".\", LUA_DIRSEP)"
        "searchpath(L, name, path, \".\", \"/\")"
        content "${content}")

    string(REPLACE
"static int readable(const char *filename)
{
  FILE *f = fopen(filename, \"r\");  /* try to open file */
  if (f == NULL) return 0;  /* open failed */
  fclose(f);
  return 1;
}"
"static int readable(const char *filename)
{
  return PHYSFS_exists(filename);
}"
        content "${content}")

    string(REPLACE
"static const lua_CFunction package_loaders[] =
{
  lj_cf_package_loader_preload,
  lj_cf_package_loader_lua,
  lj_cf_package_loader_c,
  lj_cf_package_loader_croot,
  NULL
};"
"static const lua_CFunction package_loaders[] =
{
  lj_cf_package_loader_preload,
  lj_cf_package_loader_lua,
  NULL
};"
        content "${content}")

    if(NOT content MATCHES "PHYSFS_exists")
        message(FATAL_ERROR "Failed to patch lib_package.c with PhysFS hooks!")
    endif()
    file(WRITE "${LIB_PKG}" "${content}")
    message(STATUS "Patched lib_package.c for PhysFS")
endif()

# 3. Patch lib_init.c -> guard luaopen_io behind TE4_LUA_ALLOW_GENERIC_IO
set(LIB_INIT "${LUAJIT_SRC_DIR}/lib_init.c")
file(READ "${LIB_INIT}" content)
string(REPLACE "\r\n" "\n" content "${content}")

if(NOT content MATCHES "TE4_LUA_ALLOW_GENERIC_IO")
    string(REPLACE
        "  { LUA_IOLIBNAME,\tluaopen_io },\n"
        "#ifdef TE4_LUA_ALLOW_GENERIC_IO\n  { LUA_IOLIBNAME,\tluaopen_io },\n#endif\n"
        content "${content}")
    file(WRITE "${LIB_INIT}" "${content}")
    message(STATUS "Patched lib_init.c for TE4 sandbox")
endif()

# 4. Patch luaconf.h -> always use '/' as LUA_DIRSEP (PhysFS virtual paths)
set(LUA_CONF "${LUAJIT_SRC_DIR}/luaconf.h")
file(READ "${LUA_CONF}" content)
string(REPLACE "\r\n" "\n" content "${content}")

if(content MATCHES "#if defined\\(_WIN32\\)\n#define LUA_DIRSEP")
    string(REPLACE
"#if defined(_WIN32)
#define LUA_DIRSEP\t\"\\\\\"
#else
#define LUA_DIRSEP\t\"/\"
#endif"
"#define LUA_DIRSEP\t\"/\""
        content "${content}")
    file(WRITE "${LUA_CONF}" "${content}")
    message(STATUS "Patched luaconf.h for PhysFS LUA_DIRSEP")
endif()

# 5. Patch lib_table.c -> T-Engine4 extension: table.sort(t, field_key)
# Upstream T-Engine4's LuaJIT allows passing a non-function key (e.g. \"__sqdist\" in ActorFOV.lua)
# as the 2nd argument to table.sort to compare a[key] < b[key] without Lua callback overhead.
set(LIB_TABLE "${LUAJIT_SRC_DIR}/lib_table.c")
file(READ "${LIB_TABLE}" content)
string(REPLACE "\r\n" "\n" content "${content}")

if(NOT content MATCHES "T-Engine4 index key")
    string(REPLACE
"static int sort_comp(lua_State *L, int a, int b)
{
  if (!lua_isnil(L, 2)) {  /* function? */
    int res;
    lua_pushvalue(L, 2);
    lua_pushvalue(L, a-1);  /* -1 to compensate function */
    lua_pushvalue(L, b-2);  /* -2 to compensate function and `a' */
    lua_call(L, 2, 1);
    res = lua_toboolean(L, -1);
    lua_pop(L, 1);
    return res;
  } else {  /* a < b? */
    return lua_lessthan(L, a, b);
  }
}"
"static int sort_comp(lua_State *L, int a, int b)
{
  if (lua_isfunction(L, 2)) {  /* function? */
    int res;
    lua_pushvalue(L, 2);
    lua_pushvalue(L, a-1);  /* -1 to compensate function */
    lua_pushvalue(L, b-2);  /* -2 to compensate function and `a' */
    lua_call(L, 2, 1);
    res = lua_toboolean(L, -1);
    lua_pop(L, 1);
    return res;
  } else if (!lua_isnil(L, 2)) {  /* T-Engine4 index key? */
    int res;
    lua_pushvalue(L, 2);
    lua_gettable(L, a-1);

    lua_pushvalue(L, 2);
    lua_gettable(L, b-2);
    res = lua_lessthan(L, -2, -1);
    lua_pop(L, 2);
    return res;
  } else {  /* a < b? */
    return lua_lessthan(L, a, b);
  }
}"
        content "${content}")

    string(REPLACE
"LJLIB_CF(table_sort)
{
  GCtab *t = lj_lib_checktab(L, 1);
  int32_t n = (int32_t)lj_tab_len(t);
  lua_settop(L, 2);
  if (!tvisnil(L->base+1))
    lj_lib_checkfunc(L, 2);
  auxsort(L, 1, n);
  return 0;
}"
"LJLIB_CF(table_sort)
{
  GCtab *t = lj_lib_checktab(L, 1);
  int32_t n = (int32_t)lj_tab_len(t);
  lua_settop(L, 2);
  auxsort(L, 1, n);
  return 0;
}"
        content "${content}")

    if(NOT content MATCHES "T-Engine4 index key")
        message(FATAL_ERROR "Failed to patch lib_table.c for T-Engine4 table.sort key mode!")
    endif()
    file(WRITE "${LIB_TABLE}" "${content}")
    message(STATUS "Patched lib_table.c for T-Engine4 table.sort key mode")
endif()
