/*
    TE4 - T-Engine 4 Turbo (RHI-migrated shaders.c)
    Copyright (C) 2009 - 2018 Nicolas Casalini
*/
#include "display.h"
#include "rhi/rhi.h"
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "auxiliar.h"
#include "types.h"
#include "script.h"
#include "useshader.h"
#include "main.h"
#include "te4_profiler.h"
#include <ctype.h>
#include <stdlib.h>

bool shaders_active = TRUE;

void useShader(shader_type *p, int x, int y, int w, int h, float tx, float ty, float tw, float th, float r, float g, float b, float a)
{
	if (!p || !p->shader) return;
	RhiProgram prog = (RhiProgram)p->shader;
	rhi_use_program(prog);

	float t = (float)cur_frame_tick;
	rhi_program_set_uniform_1fv(prog, p->p_tick, 1, &t);

	float d[4] = { r, g, b, a };
	rhi_program_set_uniform_4fv(prog, p->p_color, 1, d);

	float c[2] = { (float)x, (float)y };
	rhi_program_set_uniform_2fv(prog, p->p_mapcoord, 1, c);

	c[0] = (float)w; c[1] = (float)h;
	rhi_program_set_uniform_2fv(prog, p->p_texsize, 1, c);

	d[0] = tx; d[1] = ty; d[2] = tw; d[3] = th;
	rhi_program_set_uniform_4fv(prog, p->p_texcoord, 1, d);

	shader_reset_uniform *ru = p->reset_uniforms;
	while (ru) {
		switch (ru->kind) {
			case UNIFORM_NUMBER:
				rhi_program_set_uniform_1fv(prog, ru->p, 1, &ru->data.number);
				break;
			case UNIFORM_VEC2:
				rhi_program_set_uniform_2fv(prog, ru->p, 1, ru->data.vec2);
				break;
			case UNIFORM_VEC3:
				rhi_program_set_uniform_3fv(prog, ru->p, 1, ru->data.vec3);
				break;
			case UNIFORM_VEC4:
				rhi_program_set_uniform_4fv(prog, ru->p, 1, ru->data.vec4);
				break;
		}
		ru = ru->next;
	}
}

static int shader_new(lua_State *L)
{
	if (!shaders_active) return 0;
	const char *code = luaL_checkstring(L, 1);
	bool vertex = lua_toboolean(L, 2) ? true : false;

	RhiShader *s = (RhiShader *)lua_newuserdata(L, sizeof(RhiShader));
	auxiliar_setclass(L, "gl{shader}", -1);

	TE4_PROF_BEGIN(_t_sh);
	*s = rhi_shader_create(code, vertex);
	TE4_PROF_END(TE4_PROF_SHADER_COMPILE, _t_sh);
	printf("New GL Shader %u of type %d\n", *s, vertex ? 1 : 0);
	return 1;
}

static int shader_free(lua_State *L)
{
	RhiShader *s = (RhiShader *)auxiliar_checkclass(L, "gl{shader}", 1);
	rhi_shader_destroy(*s);
	*s = 0;
	lua_pushnumber(L, 1);
	return 1;
}

static int program_new(lua_State *L)
{
	if (!shaders_active) return 0;
	shader_type *p = (shader_type *)lua_newuserdata(L, sizeof(shader_type));
	auxiliar_setclass(L, "gl{program}", -1);
	p->shader = rhi_program_create();
	p->reset_uniforms = NULL;
	p->clone = FALSE;
	printf("New GL Shader program %u\n", (unsigned)p->shader);
	return 1;
}

static int program_free(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	if (!p) {
		lua_pushnumber(L, 1);
		return 1;
	}
	printf("Deleting shader %u (is clone %d)\n", (unsigned)p->shader, p->clone);
	if (!p->clone && p->shader) rhi_program_destroy((RhiProgram)p->shader);
	p->shader = 0;
	while (p->reset_uniforms) {
		shader_reset_uniform *ru = p->reset_uniforms;
		p->reset_uniforms = p->reset_uniforms->next;
		free(ru);
	}
	lua_pushnumber(L, 1);
	return 1;
}

static int program_remove_resets(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	while (p->reset_uniforms) {
		shader_reset_uniform *ru = p->reset_uniforms;
		p->reset_uniforms = p->reset_uniforms->next;
		free(ru);
	}
	return 0;
}

static int program_attach(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	RhiShader *s = (RhiShader *)auxiliar_checkclass(L, "gl{shader}", 2);
	rhi_program_attach((RhiProgram)p->shader, *s);
	return 0;
}

static int program_detach(lua_State *L)
{
	(void)L;
	return 0;
}

static int program_clone(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	shader_type *np = (shader_type *)lua_newuserdata(L, sizeof(shader_type));
	auxiliar_setclass(L, "gl{program}", -1);

	np->clone = TRUE;
	np->shader = p->shader;
	np->p_tick = p->p_tick;
	np->p_color = p->p_color;
	np->p_mapcoord = p->p_mapcoord;
	np->p_texsize = p->p_texsize;
	np->p_texcoord = p->p_texcoord;
	np->reset_uniforms = NULL;

	lua_getmetatable(L, 1);
	lua_newtable(L);
	lua_pushnil(L);
	while (lua_next(L, 3) != 0) {
		lua_pushvalue(L, -2);
		lua_pushvalue(L, -2);
		lua_rawset(L, 4);
		lua_pop(L, 1);
	}
	/* Keep reference to parent so it is not GC'ed before clone */
	lua_pushstring(L, "_parent_clone");
	lua_pushvalue(L, 1);
	lua_rawset(L, 4);

	lua_setmetatable(L, 2);
	lua_pop(L, 1);
	printf("Cloned shader %u\n", (unsigned)p->shader);
	return 1;
}

static int program_set_uniform_number(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	const char *var = luaL_checkstring(L, 2);
	RhiProgram prog = (RhiProgram)p->shader;
	RhiProgram prev = rhi_get_bound_program();
	if (prev != prog) rhi_use_program(prog);
	int loc = rhi_program_get_uniform_loc(prog, var);
	if (lua_istable(L, 3)) {
		int nb = (int)lua_objlen(L, 3);
		float *is = (float *)malloc((size_t)nb * sizeof(float));
		if (is) {
			for (int i = 0; i < nb; i++) {
				lua_rawgeti(L, 3, i + 1);
				is[i] = (float)lua_tonumber(L, -1);
				lua_pop(L, 1);
			}
			rhi_program_set_uniform_1fv(prog, loc, nb, is);
			free(is);
		}
	} else {
		float v = (float)luaL_checknumber(L, 3);
		rhi_program_set_uniform_1fv(prog, loc, 1, &v);
	}
	if (prev != prog) rhi_use_program(prev);
	return 0;
}

static int program_set_uniform_number2(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	const char *var = luaL_checkstring(L, 2);
	RhiProgram prog = (RhiProgram)p->shader;
	RhiProgram prev = rhi_get_bound_program();
	if (prev != prog) rhi_use_program(prog);
	int loc = rhi_program_get_uniform_loc(prog, var);
	if (lua_istable(L, 3)) {
		int nb = (int)lua_objlen(L, 3);
		float *is = (float *)malloc((size_t)nb * 2 * sizeof(float));
		if (is) {
			for (int i = 0; i < nb; i++) {
				lua_rawgeti(L, 3, i + 1);
				lua_rawgeti(L, -1, 1); is[i * 2 + 0] = (float)lua_tonumber(L, -1); lua_pop(L, 1);
				lua_rawgeti(L, -1, 2); is[i * 2 + 1] = (float)lua_tonumber(L, -1); lua_pop(L, 1);
				lua_pop(L, 1);
			}
			rhi_program_set_uniform_2fv(prog, loc, nb, is);
			free(is);
		}
	} else {
		float v[2] = { (float)luaL_checknumber(L, 3), (float)luaL_checknumber(L, 4) };
		rhi_program_set_uniform_2fv(prog, loc, 1, v);
	}
	if (prev != prog) rhi_use_program(prev);
	return 0;
}

static int program_set_uniform_number3(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	const char *var = luaL_checkstring(L, 2);
	RhiProgram prog = (RhiProgram)p->shader;
	RhiProgram prev = rhi_get_bound_program();
	if (prev != prog) rhi_use_program(prog);
	int loc = rhi_program_get_uniform_loc(prog, var);
	if (lua_istable(L, 3)) {
		int nb = (int)lua_objlen(L, 3);
		float *is = (float *)malloc((size_t)nb * 3 * sizeof(float));
		if (is) {
			for (int i = 0; i < nb; i++) {
				lua_rawgeti(L, 3, i + 1);
				lua_rawgeti(L, -1, 1); is[i * 3 + 0] = (float)lua_tonumber(L, -1); lua_pop(L, 1);
				lua_rawgeti(L, -1, 2); is[i * 3 + 1] = (float)lua_tonumber(L, -1); lua_pop(L, 1);
				lua_rawgeti(L, -1, 3); is[i * 3 + 2] = (float)lua_tonumber(L, -1); lua_pop(L, 1);
				lua_pop(L, 1);
			}
			rhi_program_set_uniform_3fv(prog, loc, nb, is);
			free(is);
		}
	} else {
		float v[3] = { (float)luaL_checknumber(L, 3), (float)luaL_checknumber(L, 4), (float)luaL_checknumber(L, 5) };
		rhi_program_set_uniform_3fv(prog, loc, 1, v);
	}
	if (prev != prog) rhi_use_program(prev);
	return 0;
}

static int program_set_uniform_number4(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	const char *var = luaL_checkstring(L, 2);
	RhiProgram prog = (RhiProgram)p->shader;
	RhiProgram prev = rhi_get_bound_program();
	if (prev != prog) rhi_use_program(prog);
	int loc = rhi_program_get_uniform_loc(prog, var);
	if (lua_istable(L, 3)) {
		int nb = (int)lua_objlen(L, 3);
		float *is = (float *)malloc((size_t)nb * 4 * sizeof(float));
		if (is) {
			for (int i = 0; i < nb; i++) {
				lua_rawgeti(L, 3, i + 1);
				lua_rawgeti(L, -1, 1); is[i * 4 + 0] = (float)lua_tonumber(L, -1); lua_pop(L, 1);
				lua_rawgeti(L, -1, 2); is[i * 4 + 1] = (float)lua_tonumber(L, -1); lua_pop(L, 1);
				lua_rawgeti(L, -1, 3); is[i * 4 + 2] = (float)lua_tonumber(L, -1); lua_pop(L, 1);
				lua_rawgeti(L, -1, 4); is[i * 4 + 3] = (float)lua_tonumber(L, -1); lua_pop(L, 1);
				lua_pop(L, 1);
			}
			rhi_program_set_uniform_4fv(prog, loc, nb, is);
			free(is);
		}
	} else {
		float v[4] = { (float)luaL_checknumber(L, 3), (float)luaL_checknumber(L, 4), (float)luaL_checknumber(L, 5), (float)luaL_checknumber(L, 6) };
		rhi_program_set_uniform_4fv(prog, loc, 1, v);
	}
	if (prev != prog) rhi_use_program(prev);
	return 0;
}

static int program_reset_uniform_number(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	const char *var = luaL_checkstring(L, 2);
	shader_reset_uniform *ru = (shader_reset_uniform *)malloc(sizeof(shader_reset_uniform));
	ru->next = p->reset_uniforms;
	p->reset_uniforms = ru;
	ru->p = rhi_program_get_uniform_loc((RhiProgram)p->shader, var);
	ru->kind = UNIFORM_NUMBER;
	ru->data.number = (float)luaL_checknumber(L, 3);
	return 0;
}

static int program_reset_uniform_number2(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	const char *var = luaL_checkstring(L, 2);
	shader_reset_uniform *ru = (shader_reset_uniform *)malloc(sizeof(shader_reset_uniform));
	ru->next = p->reset_uniforms;
	p->reset_uniforms = ru;
	ru->p = rhi_program_get_uniform_loc((RhiProgram)p->shader, var);
	ru->kind = UNIFORM_VEC2;
	ru->data.vec2[0] = (float)luaL_checknumber(L, 3);
	ru->data.vec2[1] = (float)luaL_checknumber(L, 4);
	return 0;
}

static int program_reset_uniform_number3(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	const char *var = luaL_checkstring(L, 2);
	shader_reset_uniform *ru = (shader_reset_uniform *)malloc(sizeof(shader_reset_uniform));
	ru->next = p->reset_uniforms;
	p->reset_uniforms = ru;
	ru->p = rhi_program_get_uniform_loc((RhiProgram)p->shader, var);
	ru->kind = UNIFORM_VEC3;
	ru->data.vec3[0] = (float)luaL_checknumber(L, 3);
	ru->data.vec3[1] = (float)luaL_checknumber(L, 4);
	ru->data.vec3[2] = (float)luaL_checknumber(L, 5);
	return 0;
}

static int program_reset_uniform_number4(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	const char *var = luaL_checkstring(L, 2);
	shader_reset_uniform *ru = (shader_reset_uniform *)malloc(sizeof(shader_reset_uniform));
	ru->next = p->reset_uniforms;
	p->reset_uniforms = ru;
	ru->p = rhi_program_get_uniform_loc((RhiProgram)p->shader, var);
	ru->kind = UNIFORM_VEC4;
	ru->data.vec4[0] = (float)luaL_checknumber(L, 3);
	ru->data.vec4[1] = (float)luaL_checknumber(L, 4);
	ru->data.vec4[2] = (float)luaL_checknumber(L, 5);
	ru->data.vec4[3] = (float)luaL_checknumber(L, 6);
	return 0;
}

static int program_set_uniform_texture(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	const char *var = luaL_checkstring(L, 2);
	int i = (int)luaL_checknumber(L, 3);
	RhiProgram prog = (RhiProgram)p->shader;
	RhiProgram prev = rhi_get_bound_program();
	if (prev != prog) rhi_use_program(prog);
	rhi_program_set_uniform_1iv(prog, rhi_program_get_uniform_loc(prog, var), 1, &i);
	if (prev != prog) rhi_use_program(prev);
	return 0;
}

static int program_set_uniform_number_fast(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	float v = (float)luaL_checknumber(L, 2);
	int pos = (int)lua_tonumber(L, lua_upvalueindex(1));
	RhiProgram prog = (RhiProgram)p->shader;
	RhiProgram prev = rhi_get_bound_program();
	if (prev != prog) rhi_use_program(prog);
	rhi_program_set_uniform_1fv(prog, pos, 1, &v);
	if (prev != prog) rhi_use_program(prev);
	return 0;
}

static int program_set_uniform_number2_fast(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	float v[2] = { (float)luaL_checknumber(L, 2), (float)luaL_checknumber(L, 3) };
	int pos = (int)lua_tonumber(L, lua_upvalueindex(1));
	RhiProgram prog = (RhiProgram)p->shader;
	RhiProgram prev = rhi_get_bound_program();
	if (prev != prog) rhi_use_program(prog);
	rhi_program_set_uniform_2fv(prog, pos, 1, v);
	if (prev != prog) rhi_use_program(prev);
	return 0;
}

static int program_set_uniform_number3_fast(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	float v[3] = { (float)luaL_checknumber(L, 2), (float)luaL_checknumber(L, 3), (float)luaL_checknumber(L, 4) };
	int pos = (int)lua_tonumber(L, lua_upvalueindex(1));
	RhiProgram prog = (RhiProgram)p->shader;
	RhiProgram prev = rhi_get_bound_program();
	if (prev != prog) rhi_use_program(prog);
	rhi_program_set_uniform_3fv(prog, pos, 1, v);
	if (prev != prog) rhi_use_program(prev);
	return 0;
}

static int program_set_uniform_number4_fast(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	float v[4] = { (float)luaL_checknumber(L, 2), (float)luaL_checknumber(L, 3), (float)luaL_checknumber(L, 4), (float)luaL_checknumber(L, 5) };
	int pos = (int)lua_tonumber(L, lua_upvalueindex(1));
	RhiProgram prog = (RhiProgram)p->shader;
	RhiProgram prev = rhi_get_bound_program();
	if (prev != prog) rhi_use_program(prog);
	rhi_program_set_uniform_4fv(prog, pos, 1, v);
	if (prev != prog) rhi_use_program(prev);
	return 0;
}

static int program_set_uniform_texture_fast(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	int i = (int)luaL_checknumber(L, 2);
	int pos = (int)lua_tonumber(L, lua_upvalueindex(1));
	RhiProgram prog = (RhiProgram)p->shader;
	RhiProgram prev = rhi_get_bound_program();
	if (prev != prog) rhi_use_program(prog);
	rhi_program_set_uniform_1iv(prog, pos, 1, &i);
	if (prev != prog) rhi_use_program(prev);
	return 0;
}

static int program_compile(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	RhiProgram prog = (RhiProgram)p->shader;

	TE4_PROF_BEGIN(_t_lnk);
	bool ok = rhi_program_link(prog);
	TE4_PROF_END(TE4_PROF_SHADER_COMPILE, _t_lnk);
	if (!ok) return 0;

	char buffer[256];
	lua_newtable(L);
	lua_pushstring(L, "__gc");
	lua_pushcfunction(L, program_free);
	lua_rawset(L, -3);

	lua_pushstring(L, "__index");
	lua_newtable(L);

	lua_getmetatable(L, 1);
	lua_pushstring(L, "__index");
	lua_rawget(L, -2);
	lua_remove(L, -2);

	lua_pushnil(L);
	while (lua_next(L, 5) != 0) {
		lua_pushvalue(L, -2);
		lua_pushvalue(L, -2);
		lua_rawset(L, 4);
		lua_pop(L, 1);
	}
	lua_pop(L, 1);

	int count = rhi_program_get_active_uniform_count(prog);
	for (int i = 0; i < count; ++i) {
		int utype = 0, uloc = -1;
		if (!rhi_program_get_active_uniform_info(prog, i, buffer, sizeof(buffer), &utype, &uloc)) continue;
		if (uloc < 0) continue;
		lua_CFunction fn = NULL;
		if (utype == 1) fn = program_set_uniform_number_fast;
		else if (utype == 2) fn = program_set_uniform_number2_fast;
		else if (utype == 3) fn = program_set_uniform_number3_fast;
		else if (utype == 4) fn = program_set_uniform_number4_fast;
		else if (utype == 5) fn = program_set_uniform_texture_fast;
		if (fn) {
			lua_pushstring(L, "uni");
			buffer[0] = (char)toupper((unsigned char)buffer[0]);
			lua_pushstring(L, buffer);
			lua_concat(L, 2);
			lua_pushnumber(L, uloc);
			lua_pushcclosure(L, fn, 1);
			lua_rawset(L, 4);
		}
	}

	lua_rawset(L, 2);
	lua_setmetatable(L, 1);

	p->p_tick     = rhi_program_get_uniform_loc(prog, "tick");
	p->p_color    = rhi_program_get_uniform_loc(prog, "displayColor");
	p->p_mapcoord = rhi_program_get_uniform_loc(prog, "mapCoord");
	p->p_texsize  = rhi_program_get_uniform_loc(prog, "texSize");
	p->p_texcoord = rhi_program_get_uniform_loc(prog, "texCoord");

	lua_pushboolean(L, TRUE);
	return 1;
}

static int program_use(lua_State *L)
{
	shader_type *p = (shader_type *)lua_touserdata(L, 1);
	bool active = lua_toboolean(L, 2) ? true : false;
	if (active) {
		RhiProgram prog = (RhiProgram)p->shader;
		rhi_use_program(prog);
		float t = (float)cur_frame_tick;
		rhi_program_set_uniform_1fv(prog, p->p_tick, 1, &t);
	} else {
		rhi_use_program(0);
	}
	return 0;
}

static int shader_is_active(lua_State *L)
{
	if (lua_isnumber(L, 1) && lua_tonumber(L, 1) == 4) {
		lua_pushboolean(L, shaders_active && (rhi_get_backend() == RHI_BACKEND_VULKAN || GLEW_EXT_gpu_shader4));
		return 1;
	}
	lua_pushboolean(L, shaders_active);
	return 1;
}

static int shader_disable(lua_State *L)
{
	(void)L;
	shaders_active = FALSE;
	return 0;
}

static const struct luaL_Reg shaderlib[] = {
	{"newShader", shader_new},
	{"newProgram", program_new},
	{"active", shader_is_active},
	{"disable", shader_disable},
	{NULL, NULL},
};

static const struct luaL_Reg program_reg[] = {
	{"__gc", program_free},
	{"clone", program_clone},
	{"compile", program_compile},
	{"attach", program_attach},
	{"detach", program_detach},
	{"paramNumber", program_set_uniform_number},
	{"paramNumber2", program_set_uniform_number2},
	{"paramNumber3", program_set_uniform_number3},
	{"paramNumber4", program_set_uniform_number4},
	{"paramTexture", program_set_uniform_texture},
	{"resetClean", program_remove_resets},
	{"resetParamNumber", program_reset_uniform_number},
	{"resetParamNumber2", program_reset_uniform_number2},
	{"resetParamNumber3", program_reset_uniform_number3},
	{"resetParamNumber4", program_reset_uniform_number4},
	{"use", program_use},
	{NULL, NULL},
};

static const struct luaL_Reg shader_reg[] = {
	{"__gc", shader_free},
	{NULL, NULL},
};

int luaopen_shaders(lua_State *L)
{
	auxiliar_newclass(L, "gl{shader}", shader_reg);
	auxiliar_newclass(L, "gl{program}", program_reg);
	luaL_openlib(L, "core.shader", shaderlib, 0);
	lua_pop(L, 1);
	return 1;
}
