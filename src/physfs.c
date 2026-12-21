/*
    TE4 - T-Engine 4
    Copyright (C) 2009 - 2018 Nicolas Casalini

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.

    Nicolas Casalini "DarkGod"
    darkgod@te4.org
*/
#include <stdlib.h>
#include <string.h>
#include "bspatch.h"
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "auxiliar.h"
#include "physfs.h"
#include "mzip.h"
#include "zlib.h"
#include "types.h"
#include "main.h"

/******************************************************************
 ******************************************************************
 *                             FS                                 *
 ******************************************************************
 ******************************************************************/

static int lua_fs_exists(lua_State *L)
{
	const char *file = luaL_checkstring(L, 1);

	lua_pushboolean(L, PHYSFS_exists(file));

	return 1;
}

static int lua_fs_isdir(lua_State *L)
{
	const char *file = luaL_checkstring(L, 1);

	lua_pushboolean(L, PHYSFS_isDirectory(file));

	return 1;
}

static int lua_fs_mkdir(lua_State *L)
{
	const char *dir = luaL_checkstring(L, 1);

	PHYSFS_mkdir(dir);

	return 0;
}

static int lua_fs_delete(lua_State *L)
{
	const char *file = luaL_checkstring(L, 1);

	PHYSFS_delete(file);

	return 0;
}

static int lua_fs_list(lua_State* L)
{
	const char *dir = luaL_checkstring(L, 1);
	bool only_dir = lua_toboolean(L, 2);

	char **rc = PHYSFS_enumerateFiles(dir);
	char **i;
	int nb = 1;
	char buf[2048];

	lua_newtable(L);
	for (i = rc; *i != NULL; i++)
	{
		strcpy(buf, dir);
		strcat(buf, "/");
		strcat(buf, *i);
		if (only_dir && (!PHYSFS_isDirectory(buf)))
			continue;

		lua_pushnumber(L, nb);
		lua_pushstring(L, *i);
		lua_settable(L, -3);
		nb++;
	}

	PHYSFS_freeList(rc);

	return 1;
}


static int lua_fs_open(lua_State *L)
{
	const char *file = luaL_checkstring(L, 1);
	const char *mode = luaL_checkstring(L, 2);

	PHYSFS_file **f = (PHYSFS_file **)lua_newuserdata(L, sizeof(PHYSFS_file *));
	auxiliar_setclass(L, "physfs{file}", -1);

	if (strchr(mode, 'w'))
		*f = PHYSFS_openWrite(file);
	else if (strchr(mode, 'a'))
		*f = PHYSFS_openAppend(file);
	else
		*f = PHYSFS_openRead(file);
	if (!*f)
	{
		lua_pop(L, 1);
		lua_pushnil(L);
		const char *error = PHYSFS_getLastError();
		lua_pushstring(L, error);
		return 2;
	}
	return 1;
}

static int lua_file_read(lua_State *L)
{
	PHYSFS_file **f = (PHYSFS_file**)auxiliar_checkclass(L, "physfs{file}", 1);
	long req = luaL_optlong(L, 2, -1);

	/* Fast path: when reading whole file or large chunk, pre-size buffer from PHYSFS_fileLength */
	PHYSFS_sint64 flen = PHYSFS_fileLength(*f);
	PHYSFS_sint64 fpos = (flen >= 0) ? PHYSFS_tell(*f) : -1;
	if (flen >= 0 && fpos >= 0 && fpos <= flen) {
		PHYSFS_sint64 remain = flen - fpos;
		size_t to_read;
		if (req < 0) {
			to_read = (size_t)remain;
		} else {
			to_read = ((PHYSFS_sint64)req < remain) ? (size_t)req : (size_t)remain;
		}
		if (to_read == 0) {
			if (req == 0) {
				lua_pushliteral(L, "");
				return 1;
			}
			return 0;
		}
		if (to_read <= (64 * 1024 * 1024)) {
			char *buf = (char*)malloc(to_read);
			if (buf) {
				PHYSFS_sint64 nr = PHYSFS_read(*f, buf, 1, (PHYSFS_uint32)to_read);
				if (nr > 0) {
					lua_pushlstring(L, buf, (size_t)nr);
					free(buf);
					return 1;
				}
				free(buf);
				if (req == 0) {
					lua_pushliteral(L, "");
					return 1;
				}
				return 0;
			}
		}
	}

	size_t n = (req < 0) ? ~((size_t)0) : (size_t)req;
	size_t rlen;  /* how much to read */
	size_t nr;  /* number of chars actually read */
	luaL_Buffer b;
	luaL_buffinit(L, &b);
	rlen = LUAL_BUFFERSIZE;  /* try to read that much each time */
	do {
		char *p = luaL_prepbuffer(&b);
		if (rlen > n) rlen = n;  /* cannot read more than asked */
		nr = PHYSFS_read(*f, p, sizeof(char), rlen);
		luaL_addsize(&b, nr);
		n -= nr;  /* still have to read `n' chars */
	} while (n > 0 && nr == rlen);  /* until end of count or eof */
	luaL_pushresult(&b);  /* close buffer */
	return (n == 0 || lua_objlen(L, -1) > 0);
}

// Buffered readLine: reads 4KB chunks instead of 1-byte PHYSFS_read calls
static int lua_file_readline(lua_State *L)
{
	PHYSFS_file **f = (PHYSFS_file**)auxiliar_checkclass(L, "physfs{file}", 1);
	char buf[102400];
	int bufsize = (int)sizeof(buf) - 1;
	int total = 0;

	if (PHYSFS_eof(*f)) return 0;

	while (total < bufsize)
	{
		PHYSFS_sint64 pos_before = PHYSFS_tell(*f);
		int chunk = bufsize - total;
		if (chunk > 4096) chunk = 4096;
		PHYSFS_sint64 nr = PHYSFS_read(*f, buf + total, 1, (PHYSFS_uint32)chunk);
		if (nr <= 0) break;

		char *nl = (char*)memchr(buf + total, '\n', (size_t)nr);
		if (nl)
		{
			int line_part = (int)(nl - (buf + total));
			int consumed = line_part + 1;
			total += line_part;
			if (total > 0 && buf[total - 1] == '\r') total--;
			if (pos_before >= 0 && consumed < (int)nr) {
				PHYSFS_seek(*f, (PHYSFS_uint64)(pos_before + consumed));
			}
			break;
		}
		total += (int)nr;
	}

	buf[total] = '\0';
	lua_pushlstring(L, buf, (size_t)total);
	return 1;
}


static int lua_file_write(lua_State *L)
{
	PHYSFS_file **f = (PHYSFS_file**)auxiliar_checkclass(L, "physfs{file}", 1);
	size_t len;
	const char *data = lua_tolstring(L, 2, &len);

	PHYSFS_write(*f, data, sizeof(char), len);

	return 0;
}

static int lua_close_file(lua_State *L)
{
	PHYSFS_file **f = (PHYSFS_file**)auxiliar_checkclass(L, "physfs{file}", 1);
	if (*f)
	{
		PHYSFS_close(*f);
		*f = NULL;
	}
	lua_pushnumber(L, 1);
	return 1;
}

static int lua_fs_zipopen(lua_State *L)
{
	const char *file = luaL_checkstring(L, 1);

	zipFile *zf = (zipFile*)lua_newuserdata(L, sizeof(zipFile*));
	auxiliar_setclass(L, "physfs{zip}", -1);

	*zf = zipOpen(file, APPEND_STATUS_CREATE);
	if (!*zf)
	{
		lua_pop(L, 1);
		lua_pushnil(L);
	}
	return 1;
}

static int lua_close_zip(lua_State *L)
{
	zipFile *zf = (zipFile*)auxiliar_checkclass(L, "physfs{zip}", 1);
	if (*zf)
	{
		zipClose(*zf, NULL);
		*zf = NULL;
	}
	lua_pushnumber(L, 1);
	return 1;
}

static int lua_zip_add(lua_State *L)
{
	zipFile *zf = (zipFile*)auxiliar_checkclass(L, "physfs{zip}", 1);
	const char *filenameinzip = luaL_checkstring(L, 2);
	size_t datalen;
	const char *data = lua_tolstring(L, 3, &datalen);
	int default_level = 1; /* Z_BEST_SPEED by default for fast saves; override via TE4_SAVE_COMPRESSION */
	const char *env_lvl = getenv("TE4_SAVE_COMPRESSION");
	if (env_lvl && *env_lvl) {
		int v = atoi(env_lvl);
		if (v >= 0 && v <= 9) default_level = v;
	}
	int opt_compress_level = luaL_optnumber(L, 4, default_level);
	if (env_lvl && *env_lvl) opt_compress_level = default_level;

	int err=0;
	zip_fileinfo zi;
	unsigned long crcFile=0;

	zi.tmz_date.tm_sec = zi.tmz_date.tm_min = zi.tmz_date.tm_hour =
	zi.tmz_date.tm_mday = zi.tmz_date.tm_mon = zi.tmz_date.tm_year = 0;
	zi.dosDate = 0;
	zi.internal_fa = 0;
	zi.external_fa = 0;

	err = zipOpenNewFileInZip3(*zf,filenameinzip,&zi,
		NULL,0,NULL,0,NULL /* comment*/,
		(opt_compress_level != 0) ? Z_DEFLATED : 0,
		opt_compress_level,0,
		/* -MAX_WBITS, DEF_MEM_LEVEL, Z_DEFAULT_STRATEGY, */
		-MAX_WBITS, DEF_MEM_LEVEL, Z_DEFAULT_STRATEGY,
		NULL,crcFile);

	if (err != ZIP_OK)
	{
		lua_pushnil(L);
		lua_pushstring(L, "could not add file to zip");
		return 2;
	}
	else
	{
		err = zipWriteInFileInZip(*zf, data, datalen);
	}

	zipCloseFileInZip(*zf);

	lua_pushboolean(L, 1);
	return 1;
}

static int lua_fs_mount(lua_State *L)
{
	const char *src = luaL_checkstring(L, 1);
	if (!physfs_check_allow_path_read(L, src)) return 0;
	const char *dest = luaL_checkstring(L, 2);
	bool append = lua_toboolean(L, 3);

	int err = PHYSFS_mount(src, dest, append);
	if (err == 0)
	{
		lua_pushnil(L);
		lua_pushstring(L, PHYSFS_getLastError());
		return 2;
	}
	lua_pushboolean(L, TRUE);

	return 1;
}

static int lua_fs_umount(lua_State *L)
{
	const char *src = luaL_checkstring(L, 1);

	int err = PHYSFS_removeFromSearchPath(src);
	if (err == 0)
	{
		lua_pushnil(L);
		lua_pushstring(L, PHYSFS_getLastError());
		return 2;
	}
	lua_pushboolean(L, TRUE);

	return 1;
}

static int lua_fs_get_real_path(lua_State *L)
{
	const char *src = luaL_checkstring(L, 1);
	char *path = PHYSFS_getDependentPath(src);
	lua_pushstring(L, path);
	free(path);
	return 1;
}

#define MAX_READWRITE_DIRS 30
static bool can_set_allowed_dirs = FALSE;
static char* allowed_dirs_write[MAX_READWRITE_DIRS];
static char* allowed_dirs_read[MAX_READWRITE_DIRS];
static int nb_allowed_dirs_write = 0;
static int nb_allowed_dirs_read = 0;
void physfs_reset_dir_allowed(lua_State *L)
{
	int i;
	for (i = 0; i < nb_allowed_dirs_write; i++) {
		free(allowed_dirs_write[i]);
		allowed_dirs_write[i] = NULL;
	}
	nb_allowed_dirs_write = 0;

	for (i = 0; i < nb_allowed_dirs_read; i++) {
		free(allowed_dirs_read[i]);
		allowed_dirs_read[i] = NULL;
	}
	nb_allowed_dirs_read = 0;

	can_set_allowed_dirs = TRUE;
}

static int lua_fs_done_dir_allowed(lua_State *L) {
	can_set_allowed_dirs = FALSE;

	int i;
	for (i = 0; i < nb_allowed_dirs_write; i++) {
		printf("%d==WRITEPATH==allowed== %s\n", i, allowed_dirs_write[i]);
	}
	for (i = 0; i < nb_allowed_dirs_read; i++) {
		printf("%d==READPATH==allowed== %s\n", i, allowed_dirs_read[i]);
	}
	return 0;
}

static char *sanize_dir_path(const char *dir, size_t len) {
	// Sanity path to remove // and such silliness
	const char *sep = PHYSFS_getDirSeparator();
	size_t sep_len = strlen(sep);
	char *sdir = calloc(len * 2, sizeof(char));
	size_t si = 0;

	bool was_sep = FALSE;
	size_t i = 0;

	// Handle subdir:/foo|/real/path
	if (strstr(dir, "subdir:/") == dir) {
		char *split = strrchr(dir, '|');
		if (split) i += split - dir + 1;
	}

	for (; i < len;) {
		// We found a separator
		if (strstr(&dir[i], sep) == &dir[i]) {
			// More than one separator, skip it
			if (was_sep) {
				i += sep_len;
			} else{
				memcpy(&sdir[si], sep, sep_len);
				i += sep_len;
				si += sep_len;
			}
			was_sep = TRUE;
		// Normal data
		} else {
			sdir[si++] = dir[i];
			i++;
			was_sep = FALSE;
		}
	}
	// If we didnt have a last separator, have one, it's on the house
	if (!was_sep) {
		memcpy(&sdir[si], sep, sep_len);
		si += sep_len;
	}
	sdir[si] = '\0';

	// printf("===sanitizing '%s' to '%s'\n", dir, sdir);
	return sdir;	
}

static int lua_fs_set_dir_allowed(lua_State *L) {
	if (!can_set_allowed_dirs) return 0;
	bool to_write = lua_toboolean(L, 2);
	if (to_write) {
		if (nb_allowed_dirs_write >= MAX_READWRITE_DIRS) return 0;
	} else {
		if (nb_allowed_dirs_read >= MAX_READWRITE_DIRS) return 0;		
	}

	size_t len = 0;
	const char *dir = luaL_checklstring(L, 1, &len);
	char *sdir = sanize_dir_path(dir, len);

	if (to_write) {
		allowed_dirs_write[nb_allowed_dirs_write] = strdup(sdir);
		nb_allowed_dirs_write++;
	}
	allowed_dirs_read[nb_allowed_dirs_read] = sdir;
	nb_allowed_dirs_read++;		
	return 0;
}

bool physfs_check_allow_path_write(lua_State *L, const char *path) {
	if (can_set_allowed_dirs) return TRUE; // As long as we're still setting stuff up we can do any path
	
	char *spath = sanize_dir_path(path, strlen(path));
	int i;
	for (i = 0; i < nb_allowed_dirs_write; i++) {
		if (strstr(spath, allowed_dirs_write[i]) == spath) {
			free(spath);
			return TRUE;
		}
	}
	printf("ERROR TRYING TO ACCESS WRITE FORBIDDEN PATH: '%s' (sanitized to '%s')\n", path, spath);
	if (L) {
		lua_pushstring(L, "FORBIDDEN WRITE PATH");
		lua_error(L);
	}
	free(spath);
	return FALSE;
}

bool physfs_check_allow_path_read(lua_State *L, const char *path) {
	if (can_set_allowed_dirs) return TRUE; // As long as we're still setting stuff up we can do any path
	
	char *spath = sanize_dir_path(path, strlen(path));
	int i;
	for (i = 0; i < nb_allowed_dirs_read; i++) {
		if (strstr(spath, allowed_dirs_read[i]) == spath) {
			free(spath);
			return TRUE;
		}
	}
	printf("ERROR TRYING TO ACCESS READ FORBIDDEN PATH: '%s' (sanitized to '%s')\n", path, spath);
	if (L) {
		lua_pushstring(L, "FORBIDDEN READ PATH");
		lua_error(L);
	}
	free(spath);
	return FALSE;
}

static int lua_fs_set_write_dir(lua_State *L)
{
	const char *src = luaL_checkstring(L, 1);
	if (!physfs_check_allow_path_write(L, src)) return 0;
	const int error = PHYSFS_setWriteDir(src);
	if (error == 0)
	{
		lua_pushnil(L);
		lua_pushstring(L, PHYSFS_getLastError());
		return 2;
	}
	lua_pushboolean(L, TRUE);
	return 1;
}

static int lua_fs_rename(lua_State *L)
{
	const char *src = luaL_checkstring(L, 1);
	const char *dst = luaL_checkstring(L, 2);
	PHYSFS_rename(src, dst);
	return 0;
}

static int lua_fs_get_write_dir(lua_State *L)
{
	lua_pushstring(L, PHYSFS_getWriteDir());
	return 1;
}

static int lua_fs_get_home_path(lua_State *L)
{
	lua_pushstring(L, TENGINE_HOME_PATH);
	return 1;
}

static int lua_fs_get_user_path(lua_State *L)
{
	if (override_home)
		lua_pushstring(L, override_home);
	else
		lua_pushstring(L, PHYSFS_getUserDir());
	return 1;
}

static int lua_fs_get_path_separator(lua_State *L)
{
	lua_pushstring(L, PHYSFS_getDirSeparator());
	return 1;
}

static void fs_list_path_double(void *data, const char *path, const char *mount)
{
	lua_State *L = (lua_State*)data;

	int nb = lua_objlen(L, -1);
	lua_pushnumber(L, nb + 1);
	lua_newtable(L);

	lua_pushliteral(L, "path");
	lua_pushstring(L, path);
	lua_settable(L, -3);

	lua_pushliteral(L, "mount");
	lua_pushstring(L, mount);
	lua_settable(L, -3);

	lua_settable(L, -3);
}

static int lua_fs_get_search_path(lua_State *L)
{
	if (!lua_toboolean(L, 1))
	{
		char **rc = PHYSFS_getSearchPath();

		char **i;
		int nb = 1;

		lua_newtable(L);
		for (i = rc; *i != NULL; i++)
		{
			lua_pushnumber(L, nb);
			lua_pushstring(L, *i);
			lua_settable(L, -3);
			nb++;
		}

		PHYSFS_freeList(rc);
	}
	else
	{
		lua_newtable(L);
		PHYSFS_getSearchPathCallbackWithMount(fs_list_path_double, L);
	}
	return 1;
}

static int lua_patch_file(lua_State *L)
{
	char *infile = PHYSFS_getDependentPath(luaL_checkstring(L, 1));
	char *outfile = PHYSFS_getDependentPath(luaL_checkstring(L, 2));
	char *patchfile = PHYSFS_getDependentPath(luaL_checkstring(L, 3));

	printf("BSPATCH: %s + %s => %s\n", infile, patchfile, outfile);

	int ret = bspatch(infile, outfile, patchfile);

	free(infile);
	free(outfile);
	free(patchfile);

	if (!ret)
	{
		lua_pushboolean(L, TRUE);
		return 1;
	}
	else
	{
		lua_pushnil(L);
		return 1;
	}
}

static const struct luaL_Reg fslib[] =
{
	// {"patchFile", lua_patch_file}, // unused
	{"open", lua_fs_open},
	{"zipOpen", lua_fs_zipopen},
	{"exists", lua_fs_exists},
	{"rename", lua_fs_rename},
	{"mkdir", lua_fs_mkdir},
	{"isdir", lua_fs_isdir},
	{"delete", lua_fs_delete},
	{"list", lua_fs_list},
	{"setPathAllowed", lua_fs_set_dir_allowed},
	{"doneSettingPathAllowed", lua_fs_done_dir_allowed},
	{"setWritePath", lua_fs_set_write_dir},
	{"getWritePath", lua_fs_get_write_dir},
	{"getPathSeparator", lua_fs_get_path_separator},
	{"getRealPath", lua_fs_get_real_path},
	{"getUserPath", lua_fs_get_user_path},
	{"getHomePath", lua_fs_get_home_path},
	{"getSearchPath", lua_fs_get_search_path},
	{"mount", lua_fs_mount},
	{"umount", lua_fs_umount},
	{NULL, NULL},
};

static const struct luaL_Reg fsfile_reg[] =
{
	{"__gc", lua_close_file},
	{"close", lua_close_file},
	{"read", lua_file_read},
	{"readLine", lua_file_readline},
	{"write", lua_file_write},
	{NULL, NULL},
};

static const struct luaL_Reg fszipfile_reg[] =
{
	{"__gc", lua_close_zip},
	{"close", lua_close_zip},
	{"add", lua_zip_add},
	{NULL, NULL},
};

int luaopen_physfs(lua_State *L)
{
	auxiliar_newclass(L, "physfs{file}", fsfile_reg);
	auxiliar_newclass(L, "physfs{zip}", fszipfile_reg);
	luaL_openlib(L, "fs", fslib, 0);

	lua_settop(L, 0);
	return 1;
}
