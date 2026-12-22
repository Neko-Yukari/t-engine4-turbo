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
#include "display.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <math.h>
#include <sys/time.h>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "luasocket.h"
#include "luasocket/mime.h"
#include "SFMT.h"

#include "rhi/rhi.h"
#ifdef TE4_ENABLE_VULKAN
#include "SDL_vulkan.h"
#endif
#include "types.h"
#include "script.h"
#include "physfs.h"
#include "physfsrwops.h"
#include "core_lua.h"
#include "wfc/lua_wfc_external.h"
#include "getself.h"
#include "music.h"
#include "img_cache.h"
#include "bc_cache.h"
#include "serial.h"
#include "profile.h"
#include "te4_profiler.h"
#include <png.h>
#include "main.h"
#include "te4web.h"
#include "lua_externs.h"
#include "runner/core.h"
#ifdef SELFEXE_WINDOWS
#include <windows.h>
#include <imm.h>
#include <io.h>
#include "SDL_syswm.h"

static HWND te4_get_hwnd(SDL_Window *win)
{
	if (!win) return NULL;
	SDL_SysWMinfo wmi;
	SDL_VERSION(&wmi.version);
	if (SDL_GetWindowWMInfo(win, &wmi) && wmi.subsystem == SDL_SYSWM_WINDOWS) {
		return wmi.info.win.window;
	}
	return NULL;
}

static void te4_apply_win32_dark_titlebar(SDL_Window *win)
{
	HWND hwnd = te4_get_hwnd(win);
	if (!hwnd) return;
	typedef HRESULT (WINAPI *PFN_DwmSetWindowAttribute)(HWND, DWORD, LPCVOID, DWORD);
	HMODULE dwm = LoadLibraryA("dwmapi.dll");
	if (!dwm) return;
	PFN_DwmSetWindowAttribute pfn = (PFN_DwmSetWindowAttribute)GetProcAddress(dwm, "DwmSetWindowAttribute");
	if (pfn) {
		BOOL dark = TRUE;
		/* DWMWA_USE_IMMERSIVE_DARK_MODE = 20 (Win10 20H1+/Win11), fallback 19 */
		if (FAILED(pfn(hwnd, 20, &dark, sizeof(dark)))) {
			pfn(hwnd, 19, &dark, sizeof(dark));
		}
	}
	FreeLibrary(dwm);
}
#endif
#ifdef SELFEXE_WINDOWS
static LONG WINAPI te4_unhandled_exception_filter(EXCEPTION_POINTERS *ep)
{
	if (ep && ep->ExceptionRecord) {
		void *addr = ep->ExceptionRecord->ExceptionAddress;
		char mod_path[MAX_PATH] = "unknown";
		uintptr_t mod_offset = (uintptr_t)addr;
		HMODULE hmod = NULL;
		if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		                       (LPCSTR)addr, &hmod) && hmod) {
			GetModuleFileNameA(hmod, mod_path, sizeof(mod_path));
			mod_offset = (uintptr_t)addr - (uintptr_t)hmod;
		}
		printf("[CRASH] Unhandled exception 0x%08lx at 0x%p (%s+0x%lx)\n",
		       (unsigned long)ep->ExceptionRecord->ExceptionCode,
		       addr, mod_path, (unsigned long)mod_offset);
	}
	fflush(stdout);
	_commit(_fileno(stdout));
	return EXCEPTION_CONTINUE_SEARCH;
}
#endif

#define WIDTH 800
#define HEIGHT 600
#define DEFAULT_IDLE_FPS (30)
#define DEFAULT_MINIMIZED_FPS (5)
#define WINDOW_ICON_PATH ("/engines/default/data/gfx/te4-icon.png")
#define JOY_DEADZONE 0.21
#ifdef SELFEXE_WINDOWS
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
typedef HANDLE (WINAPI *PFN_CreateWaitableTimerExW)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
static HANDLE s_pacer_timer = NULL;
static void pacer_init_win32(void) {
	if (s_pacer_timer) return;
	HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
	if (k32) {
		PFN_CreateWaitableTimerExW fn = (PFN_CreateWaitableTimerExW)GetProcAddress(k32, "CreateWaitableTimerExW");
		if (fn) s_pacer_timer = fn(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
	}
	if (!s_pacer_timer) s_pacer_timer = CreateWaitableTimerW(NULL, TRUE, NULL);
}
static void pacer_sleep_us(int64_t wait_us) {
	if (wait_us <= 0) return;
	if (wait_us > 1500 && s_pacer_timer) {
		LARGE_INTEGER due;
		due.QuadPart = -((wait_us - 1000) * 10LL);
		if (SetWaitableTimer(s_pacer_timer, &due, 0, NULL, NULL, FALSE)) {
			WaitForSingleObject(s_pacer_timer, (DWORD)((wait_us / 1000) + 5));
		}
	}
}
#endif
#ifdef SELFEXE_WINDOWS
// Request dedicated high-performance GPU on hybrid graphics laptops (NVIDIA Optimus / AMD Switchable)
__declspec( dllexport ) DWORD NvOptimusEnablement                = 0x00000001;
__declspec( dllexport ) int AmdPowerXpressRequestHighPerformance = 1;
#endif

int start_xpos = -1, start_ypos = -1;
bool ignore_window_change_pos = FALSE;
char *override_home = NULL;
int g_argc = 0;
char **g_argv;
float screen_zoom = 1;
int g_win_w = WIDTH;
int g_win_h = HEIGHT;
int g_drawable_w = WIDTH;
int g_drawable_h = HEIGHT;
bool g_vsync = FALSE;
static bool g_vk_validation = FALSE;
static RhiBackendType g_req_backend = RHI_BACKEND_AUTO;
static const char *g_dump_frame_path = NULL;
static int g_dump_frame_counter = 0;
static bool g_dump_frame_done = FALSE;

static void te4_dump_screen_png(const char *path, int w, int h) {
	if (!path || w <= 0 || h <= 0) return;
	unsigned char *rgb = (unsigned char *)malloc((size_t)w * (size_t)h * 3);
	if (!rgb) return;
	rhi_read_screen_rgb(0, 0, w, h, rgb);
	FILE *fp = fopen(path, "wb");
	if (!fp) { free(rgb); return; }
	png_structp png_ptr = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
	png_infop info_ptr = png_ptr ? png_create_info_struct(png_ptr) : NULL;
	if (!png_ptr || !info_ptr || setjmp(png_jmpbuf(png_ptr))) {
		if (png_ptr) png_destroy_write_struct(&png_ptr, &info_ptr);
		fclose(fp); free(rgb); return;
	}
	png_init_io(png_ptr, fp);
	png_set_IHDR(png_ptr, info_ptr, (png_uint_32)w, (png_uint_32)h, 8, PNG_COLOR_TYPE_RGB,
	             PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
	png_bytep *rows = (png_bytep *)malloc((size_t)h * sizeof(png_bytep));
	for (int y = 0; y < h; y++) {
		rows[y] = (png_bytep)(rgb + (size_t)(h - 1 - y) * (size_t)w * 3);
	}
	png_set_rows(png_ptr, info_ptr, rows);
	png_write_png(png_ptr, info_ptr, PNG_TRANSFORM_IDENTITY, NULL);
	png_destroy_write_struct(&png_ptr, &info_ptr);
	free(rows);
	fclose(fp);
	free(rgb);
	printf("[DUMP_FRAME] Saved %dx%d PNG to %s (backend=%s)\n", w, h, path, rhi_get_backend_name());
	fflush(stdout);
}
static bool g_minimized = FALSE;
static bool g_focused = TRUE;
static bool s_win_shown = FALSE;
static int g_override_fps = 0;
#ifdef SELFEXE_WINDOWS
static bool s_ime_attached = TRUE;
static HWND s_ime_hwnd = NULL;
static SDL_Rect s_last_ime_rect = { -1, -1, -1, -1 };
#endif
SDL_Window *window = NULL;
SDL_Surface *windowIconSurface = NULL;
SDL_GLContext maincontext = NULL; /* Unused when RHI manages context */
SDL_Joystick* gamepad = NULL;
SDL_GameController* gamecontroller = NULL;
bool is_fullscreen = FALSE;
bool is_borderless = FALSE;
static lua_State *L = NULL;
int nb_cpus;
bool no_debug = FALSE;
bool safe_mode = FALSE;
int current_mousehandler = LUA_NOREF;
int current_keyhandler = LUA_NOREF;
int current_game = LUA_NOREF;
core_boot_type *core_def = NULL;
bool exit_engine = FALSE;
bool no_sound = FALSE;
bool no_steam = FALSE;
bool isActive = TRUE;
bool tickPaused = FALSE;
bool anims_paused = FALSE;
int mouse_cursor_ox, mouse_cursor_oy;
int mouse_drag_w = 32, mouse_drag_h = 32;
int mouse_drag_tex = 0, mouse_drag_tex_ref = LUA_NOREF;
int mousex = 0, mousey = 0;
float gamma_correction = 1;
int cur_frame_tick = 0;
int frame_tick_paused_time = 0;
/* The currently requested fps for the program */
int requested_fps = 30;
/* The requested fps for when the program is idle (i.e., doesn't have focus) */
int requested_fps_idle = DEFAULT_IDLE_FPS;
/* The currently "saved" fps, used for idle transitions. */
int requested_fps_idle_saved = 0;
bool forbid_idle_mode = FALSE;
bool no_connectivity = FALSE;

bool desktop_gamma_set = FALSE;
float desktop_gamma = 1.0;

SDL_TimerID display_timer_id = 0;
SDL_TimerID realtime_timer_id = 0;

/* OpenGL capabilities */
GLint max_texture_size = 1024;
extern bool shaders_active;
bool fbo_active;
bool multitexture_active;

/* Error handling */
lua_err_type *last_lua_error_head = NULL, *last_lua_error_tail = NULL;

/*
 * Locks for thread safety with respect to the rendering and realtime timers.
 * The locks are used to control access to each timer's respective id and flag.
 */
SDL_mutex *renderingLock;
SDL_mutex *realtimeLock;
int redraw_pending = 0;
int realtime_pending = 0;

/*
 * Used to clean up a lock and its corresponding timer/flag.
 *
 * @param lock
 *  The lock which is used by the timer and its event handler.
 *
 * @param timer
 *  The id of the timer to clean up.
 *
 * @param timerFlag
 *  The flag variable that timer and its events use.
 *
 */
static void cleanupTimerLock(SDL_mutex *lock, SDL_TimerID *timer, int *timerFlag);

/*
 * Handles transitions to and from idle mode.
 *
 * A transition is only performed if the game already has a running render timer
 *  and there is an actual idle->normal or normal->idle transition.
 *
 * @param goIdle
 *  Return to normal game rendering speed if zero, go idle otherwise.
 */
static void handleIdleTransition(int goIdle);

void del_lua_error()
{
	lua_err_type *cur = last_lua_error_head;
	while (cur)
	{
		if (cur->err_msg) free(cur->err_msg);
		if (cur->file) free(cur->file);
		if (cur->func) free(cur->func);

		lua_err_type *ocur = cur;
		cur = cur->next;
		free(ocur);
	}

	last_lua_error_head = NULL;
	last_lua_error_tail = NULL;
}

static void new_lua_error(const char *err)
{
	del_lua_error();

	lua_err_type *cur = calloc(1, sizeof(lua_err_type));
	cur->err_msg = strdup(err);
	cur->next = NULL;

	last_lua_error_head = cur;
	last_lua_error_tail = cur;
}

static void add_lua_error(const char *file, int line, const char *func)
{
	lua_err_type *cur = calloc(1, sizeof(lua_err_type));
	cur->err_msg = NULL;
	cur->file = strdup(file);
	cur->line = line;
	cur->func = strdup(func);
	cur->next = NULL;

	last_lua_error_tail->next = cur;
	last_lua_error_tail = cur;
}

static int traceback (lua_State *L) {
	lua_Debug ar;
	int n = 0;
	printf("Lua Error: %s\n", lua_tostring(L, 1));
	while(lua_getstack(L, n++, &ar)) {
		lua_getinfo(L, "nSl", &ar);
		printf("\tAt %s:%d %s\n", ar.short_src, ar.currentline, ar.name?ar.name:"");
	}

	// Do it again for the lua error popup, if needed
	if (1)
	{
		n = 0;
		new_lua_error(lua_tostring(L, 1));
		while(lua_getstack(L, n++, &ar)) {
			lua_getinfo(L, "nSl", &ar);
			add_lua_error(ar.short_src, ar.currentline, ar.name?ar.name:"");
		}
	}
	fflush(stdout);
	return 1;
}

void stackDump (lua_State *L) {
	int i=lua_gettop(L);
	printf(" ----------------  Stack Dump ----------------\n" );
	while(  i   ) {
		int t = lua_type(L, i);
		switch (t) {
		case LUA_TSTRING:
			printf("%d:`%s'\n", i, lua_tostring(L, i));
			break;
		case LUA_TBOOLEAN:
			printf("%d: %s\n",i,lua_toboolean(L, i) ? "true" : "false");
			break;
		case LUA_TNUMBER:
			printf("%d: %g\n",  i, lua_tonumber(L, i));
			break;
		default:
#if defined(__PTRDIFF_TYPE__)
			if((sizeof(__PTRDIFF_TYPE__) == sizeof(long int)))
			{ printf("%d: %s // %lx\n", i, lua_typename(L, t), (unsigned long int)lua_topointer(L, i)); }
			else
			{ printf("%d: %s // %x\n", i, lua_typename(L, t), (unsigned int)lua_topointer(L, i)); }
#else
			printf("%d: %s // %x\n", i, lua_typename(L, t), lua_topointer(L, i));
#endif
			break;
		}
		i--;
	}
	printf("--------------- Stack Dump Finished ---------------\n" );
	fflush(stdout);
}

int docall (lua_State *L, int narg, int nret)
{
#if 1
	int status;
	int base = lua_gettop(L) - narg;  /* function index */
//	printf("<===%d (%d)\n", base, narg);
	lua_pushcfunction(L, traceback);  /* push traceback function */
	lua_insert(L, base);  /* put it under chunk and args */
	status = lua_pcall(L, narg, nret, base);
	lua_remove(L, base);  /* remove traceback function */
	/* force a complete garbage collection in case of errors */
	if (status != 0) { lua_pop(L, 1); lua_gc(L, LUA_GCCOLLECT, 0); }
//	printf(">===%d (%d) [%d]\n", lua_gettop(L), nret, status);
	if (lua_gettop(L) != nret + (base - 1))
	{
		stackDump(L);
//		assert(0);
		lua_settop(L, base);
	}
	return status;
#else
	int status=0;
	int base = lua_gettop(L) - narg;  /* function index */
	lua_call(L, narg, nret);
	return status;
#endif
}

/* No print function, does .. nothing */
int noprint(lua_State *L)
{
	return 0;
}

// define our data that is passed to our redraw function
typedef struct {
	Uint32 color;
} MainStateData;

int event_filter(void *userdata, SDL_Event* event)
{
	// Do not allow the user to close without asking the game to know about it
	if (event->type == SDL_QUIT && (current_game != LUA_NOREF))
	{
		lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
		lua_pushstring(L, "onQuit");
		lua_gettable(L, -2);
		lua_remove(L, -2);
		lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
		docall(L, 1, 0);

		return 0;
	}
	return 1;
}

#define MIN(a,b) ((a < b) ? a : b)
#define MAX(a,b) ((a < b) ? b : a)

extern SDL_Cursor *mouse_cursor;
extern SDL_Cursor *mouse_cursor_down;
#ifdef SELFEXE_WINDOWS
static void te4_sync_ime_state(lua_State *Ls)
{
	HWND hwnd = te4_get_hwnd(window);
	if (!hwnd) return;

	bool want_ime = FALSE;
	SDL_Rect ime_rect = { 0, g_win_h > 40 ? g_win_h - 40 : 0, g_win_w > 0 ? g_win_w : 1, 40 };

	if (browsers_count > 0) {
		want_ime = TRUE;
	} else if (Ls != NULL && current_game != LUA_NOREF) {
		int top = lua_gettop(Ls);
		lua_rawgeti(Ls, LUA_REGISTRYINDEX, current_game);
		if (lua_istable(Ls, -1)) {
			lua_getfield(Ls, -1, "dialogs");
			if (lua_istable(Ls, -1)) {
				size_t n = lua_objlen(Ls, -1);
				if (n > 0) {
					lua_rawgeti(Ls, -1, (int)n);
					if (lua_istable(Ls, -1)) {
						lua_getfield(Ls, -1, "__CLASSNAME");
						const char *dlg_cls = lua_isstring(Ls, -1) ? lua_tostring(Ls, -1) : NULL;
						if (dlg_cls && strcmp(dlg_cls, "engine.DebugConsole") == 0) {
							want_ime = TRUE;
						}
						lua_pop(Ls, 1);

						if (!want_ime) {
							lua_getfield(Ls, -1, "focus_ui");
							if (lua_istable(Ls, -1)) {
								lua_getfield(Ls, -1, "ui");
								if (lua_istable(Ls, -1)) {
									lua_getfield(Ls, -1, "__CLASSNAME");
									const char *ui_cls = lua_isstring(Ls, -1) ? lua_tostring(Ls, -1) : NULL;
									lua_pop(Ls, 1);
									if (ui_cls && strcmp(ui_cls, "engine.ui.Textbox") == 0) {
										want_ime = TRUE;
										/* Compute candidate window position from dialog + textbox geometry */
										double dx = 0, dy = 0, fx = 0, fy = 0, uw = 120, uh = 28;
										lua_getfield(Ls, -3, "display_x");
										if (lua_isnumber(Ls, -1)) dx = lua_tonumber(Ls, -1);
										lua_pop(Ls, 1);
										lua_getfield(Ls, -3, "display_y");
										if (lua_isnumber(Ls, -1)) dy = lua_tonumber(Ls, -1);
										lua_pop(Ls, 1);
										lua_getfield(Ls, -2, "x");
										if (lua_isnumber(Ls, -1)) fx = lua_tonumber(Ls, -1);
										lua_pop(Ls, 1);
										lua_getfield(Ls, -2, "y");
										if (lua_isnumber(Ls, -1)) fy = lua_tonumber(Ls, -1);
										lua_pop(Ls, 1);
										lua_getfield(Ls, -1, "w");
										if (lua_isnumber(Ls, -1)) uw = lua_tonumber(Ls, -1);
										lua_pop(Ls, 1);
										lua_getfield(Ls, -1, "h");
										if (lua_isnumber(Ls, -1)) uh = lua_tonumber(Ls, -1);
										lua_pop(Ls, 1);

										int rx = (int)((dx + fx) * screen_zoom);
										int ry = (int)((dy + fy) * screen_zoom);
										int rw = (int)(uw * screen_zoom);
										int rh = (int)(uh * screen_zoom);
										if (rx < 0) rx = 0;
										if (ry < 0) ry = 0;
										if (rw < 1) rw = 1;
										if (rh < 1) rh = 1;
										if (g_win_w > 0 && rx >= g_win_w) rx = g_win_w - 1;
										if (g_win_h > 0 && ry >= g_win_h) ry = g_win_h - 1;
										ime_rect.x = rx;
										ime_rect.y = ry;
										ime_rect.w = rw;
										ime_rect.h = rh;
									}
								}
								lua_pop(Ls, 1); /* ui */
							}
							lua_pop(Ls, 1); /* focus_ui */
						}
					}
					lua_pop(Ls, 1); /* top dialog */
				}
			}
			lua_pop(Ls, 1); /* dialogs */
		}
		lua_settop(Ls, top);
	}

	/* Detach Win32 IME outside textboxes while keeping SDL_StartTextInput active for WM_CHAR ASCII binds */
	if (hwnd != s_ime_hwnd || want_ime != s_ime_attached) {
		ImmAssociateContextEx(hwnd, NULL, want_ime ? IACE_DEFAULT : 0);
		s_ime_hwnd = hwnd;
		s_ime_attached = want_ime;
	}
	if (want_ime && (ime_rect.x != s_last_ime_rect.x || ime_rect.y != s_last_ime_rect.y ||
	                 ime_rect.w != s_last_ime_rect.w || ime_rect.h != s_last_ime_rect.h)) {
		s_last_ime_rect = ime_rect;
		SDL_SetTextInputRect(&ime_rect);
	}
}
#else
static void te4_sync_ime_state(lua_State *Ls) { (void)Ls; }
#endif

bool on_event(SDL_Event *event)
{
	switch (event->type) {
	case SDL_TEXTINPUT:
		if (current_keyhandler != LUA_NOREF)
		{
			static Uint32 lastts = 0;
			static char last_text[SDL_TEXTINPUTEVENT_TEXT_SIZE] = {0};
			if (browsers_count) { // Somehow CEF3 makes keys sometime arrive duplicated, so prevent that here
				if (event->text.timestamp == lastts && strcmp(last_text, event->text.text) == 0) break;
				if ((event->text.timestamp - lastts < 3) && strcmp(last_text, event->text.text) == 0) break;
			}
			lastts = event->text.timestamp;
			strncpy(last_text, event->text.text, sizeof(last_text) - 1);
			last_text[sizeof(last_text) - 1] = '\0';

			SDL_Keymod _pKeyState = SDL_GetModState();
			const unsigned char *p = (const unsigned char *)event->text.text;
			while (*p) {
				size_t cp_len = 1;
				if ((*p & 0x80) == 0x00) cp_len = 1;
				else if ((*p & 0xE0) == 0xC0 && p[1]) cp_len = 2;
				else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) cp_len = 3;
				else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) cp_len = 4;

				lua_rawgeti(L, LUA_REGISTRYINDEX, current_keyhandler);
				lua_pushstring(L, "receiveKey");
				lua_gettable(L, -2);
				lua_remove(L, -2);
				lua_rawgeti(L, LUA_REGISTRYINDEX, current_keyhandler);
				lua_pushnumber(L, 0);

				lua_pushboolean(L, (_pKeyState & KMOD_CTRL) ? TRUE : FALSE);
				lua_pushboolean(L, (_pKeyState & KMOD_SHIFT) ? TRUE : FALSE);
				lua_pushboolean(L, (_pKeyState & KMOD_ALT) ? TRUE : FALSE);
				lua_pushboolean(L, (_pKeyState & KMOD_GUI) ? TRUE : FALSE);

				lua_pushlstring(L, (const char *)p, cp_len);
				lua_pushboolean(L, FALSE);
				lua_pushnil(L);
				lua_pushnil(L);
				lua_pushnumber(L, 0);

				docall(L, 11, 0);
				p += cp_len;
			}
		}
		return TRUE;
	case SDL_KEYDOWN:
	case SDL_KEYUP:
		if (current_keyhandler != LUA_NOREF)
		{
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_keyhandler);
			lua_pushstring(L, "receiveKey");
			lua_gettable(L, -2);
			lua_remove(L, -2);
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_keyhandler);
			lua_pushnumber(L, event->key.keysym.scancode);

			SDL_Keymod _pKeyState = SDL_GetModState();
			lua_pushboolean(L, (_pKeyState & KMOD_CTRL) ? TRUE : FALSE);
			lua_pushboolean(L, (_pKeyState & KMOD_SHIFT) ? TRUE : FALSE);
			lua_pushboolean(L, (_pKeyState & KMOD_ALT) ? TRUE : FALSE);
			lua_pushboolean(L, (_pKeyState & KMOD_GUI) ? TRUE : FALSE);

			lua_pushnil(L);
			lua_pushboolean(L, (event->type == SDL_KEYUP) ? TRUE : FALSE);

			/* Convert unicode UCS-2 to UTF8 string */
			if (event->key.keysym.sym)
			{
				wchar_t wc = event->key.keysym.sym;

				char buf[4] = {0,0,0,0};
				if (wc < 0x80)
				{
					buf[0] = wc;
				}
				else if (wc < 0x800)
				{
					buf[0] = (0xC0 | wc>>6);
					buf[1] = (0x80 | (wc & 0x3F));
				}
				else
				{
					buf[0] = (0xE0 | wc>>12);
					buf[1] = (0x80 | (wc>>6 & 0x3F));
					buf[2] = (0x80 | (wc & 0x3F));
				}

				lua_pushstring(L, buf);
			}
			else
				lua_pushnil(L);

			lua_pushnil(L);
			lua_pushnumber(L, event->key.keysym.sym);

			docall(L, 11, 0);
		}
		return TRUE;
	case SDL_MOUSEBUTTONDOWN:
	case SDL_MOUSEBUTTONUP:
		if (event->type == SDL_MOUSEBUTTONDOWN) SDL_SetCursor(mouse_cursor_down);
		else SDL_SetCursor(mouse_cursor);

		if (current_mousehandler != LUA_NOREF)
		{
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_mousehandler);
			lua_pushstring(L, "receiveMouse");
			lua_gettable(L, -2);
			lua_remove(L, -2);
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_mousehandler);
			switch (event->button.button)
			{
			case SDL_BUTTON_LEFT:
#if 1
				{
				SDL_Keymod _pKeyState = SDL_GetModState();
				if (_pKeyState & KMOD_ALT) lua_pushstring(L, "right");
				else lua_pushstring(L, "left");
				}
#else
				lua_pushstring(L, "left");
#endif
				break;
			case SDL_BUTTON_MIDDLE:
				lua_pushstring(L, "middle");
				break;
			case SDL_BUTTON_RIGHT:
				lua_pushstring(L, "right");
				break;
			default:
				lua_pushstring(L, "button");
				lua_pushnumber(L, event->button.button);
				lua_concat(L, 2);
				break;
			}
			lua_pushnumber(L, event->button.x / screen_zoom);
			lua_pushnumber(L, event->button.y / screen_zoom);
			lua_pushboolean(L, (event->type == SDL_MOUSEBUTTONUP) ? TRUE : FALSE);
			docall(L, 5, 0);
		}
		return TRUE;
	case SDL_MOUSEWHEEL:
		if (current_mousehandler != LUA_NOREF)
		{
			static float wheel_acc_y = 0.0f;
			static float wheel_acc_x = 0.0f;
			static Uint32 last_wheel_ms = 0;
			Uint32 now_ms = SDL_GetTicks();
			if (now_ms - last_wheel_ms > 400) {
				wheel_acc_y = 0.0f;
				wheel_acc_x = 0.0f;
			}
			last_wheel_ms = now_ms;

			float dy = event->wheel.preciseY;
			float dx = event->wheel.preciseX;
			if (dy == 0.0f && dx == 0.0f) {
				dy = (float)event->wheel.y;
				dx = (float)event->wheel.x;
			}
			if (event->wheel.direction == SDL_MOUSEWHEEL_FLIPPED) {
				dy = -dy;
				dx = -dx;
			}
			if ((dy > 0.0f && wheel_acc_y < 0.0f) || (dy < 0.0f && wheel_acc_y > 0.0f)) wheel_acc_y = 0.0f;
			if ((dx > 0.0f && wheel_acc_x < 0.0f) || (dx < 0.0f && wheel_acc_x > 0.0f)) wheel_acc_x = 0.0f;
			wheel_acc_y += dy;
			wheel_acc_x += dx;

			int x = 0, y = 0;
			SDL_GetMouseState(&x, &y);

			int emitted = 0;
			while (emitted < 5 && (wheel_acc_y >= 1.0f || wheel_acc_y <= -1.0f || wheel_acc_x >= 1.0f || wheel_acc_x <= -1.0f)) {
				const char *btn = "wheelnone";
				if (wheel_acc_y >= 1.0f) { btn = "wheelup"; wheel_acc_y -= 1.0f; }
				else if (wheel_acc_y <= -1.0f) { btn = "wheeldown"; wheel_acc_y += 1.0f; }
				else if (wheel_acc_x >= 1.0f) { btn = "wheelright"; wheel_acc_x -= 1.0f; }
				else if (wheel_acc_x <= -1.0f) { btn = "wheelleft"; wheel_acc_x += 1.0f; }

				for (int i = 0; i <= 1; i++) {
					lua_rawgeti(L, LUA_REGISTRYINDEX, current_mousehandler);
					lua_pushstring(L, "receiveMouse");
					lua_gettable(L, -2);
					lua_remove(L, -2);
					lua_rawgeti(L, LUA_REGISTRYINDEX, current_mousehandler);
					lua_pushstring(L, btn);
					lua_pushnumber(L, x / screen_zoom);
					lua_pushnumber(L, y / screen_zoom);
					lua_pushboolean(L, i);
					docall(L, 5, 0);
				}
				emitted++;
			}
		}
		return TRUE;
	case SDL_MOUSEMOTION:
		mousex = event->motion.x / screen_zoom;
		mousey = event->motion.y / screen_zoom;

		if (current_mousehandler != LUA_NOREF)
		{
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_mousehandler);
			lua_pushstring(L, "receiveMouseMotion");
			lua_gettable(L, -2);
			lua_remove(L, -2);
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_mousehandler);
			if (event->motion.state & SDL_BUTTON(1)) lua_pushstring(L, "left");
			else if (event->motion.state & SDL_BUTTON(2)) lua_pushstring(L, "middle");
			else if (event->motion.state & SDL_BUTTON(3)) lua_pushstring(L, "right");
			else if (event->motion.state & SDL_BUTTON(4)) lua_pushstring(L, "wheelup");
			else if (event->motion.state & SDL_BUTTON(5)) lua_pushstring(L, "wheeldown");
			else lua_pushstring(L, "none");
			lua_pushnumber(L, event->motion.x / screen_zoom);
			lua_pushnumber(L, event->motion.y / screen_zoom);
			lua_pushnumber(L, event->motion.xrel);
			lua_pushnumber(L, event->motion.yrel);
			docall(L, 6, 0);
		}
		return TRUE;
	case SDL_FINGERDOWN:
	case SDL_FINGERUP:
		if (current_mousehandler != LUA_NOREF)
		{
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_mousehandler);
			lua_pushstring(L, "receiveTouch");
			lua_gettable(L, -2);
			lua_remove(L, -2);
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_mousehandler);
			lua_pushnumber(L, event->tfinger.fingerId);
			lua_pushnumber(L, event->tfinger.x / screen_zoom);
			lua_pushnumber(L, event->tfinger.y / screen_zoom);
			lua_pushnumber(L, event->tfinger.dx);
			lua_pushnumber(L, event->tfinger.dy);
			lua_pushnumber(L, event->tfinger.pressure);
			lua_pushboolean(L, (event->type == SDL_FINGERUP) ? TRUE : FALSE);
			docall(L, 8, 0);
		}
		return TRUE;
	case SDL_FINGERMOTION:
		if (current_mousehandler != LUA_NOREF)
		{
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_mousehandler);
			lua_pushstring(L, "receiveTouchMotion");
			lua_gettable(L, -2);
			lua_remove(L, -2);
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_mousehandler);
			lua_pushnumber(L, event->tfinger.fingerId);
			lua_pushnumber(L, event->tfinger.x / screen_zoom);
			lua_pushnumber(L, event->tfinger.y / screen_zoom);
			lua_pushnumber(L, event->tfinger.dx);
			lua_pushnumber(L, event->tfinger.dy);
			lua_pushnumber(L, event->tfinger.pressure);
			docall(L, 7, 0);
		}
		return TRUE;
	case SDL_MULTIGESTURE:
		if (current_mousehandler != LUA_NOREF)
		{
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_mousehandler);
			lua_pushstring(L, "receiveTouchGesture");
			lua_gettable(L, -2);
			lua_remove(L, -2);
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_mousehandler);
			lua_pushnumber(L, event->mgesture.numFingers);
			lua_pushnumber(L, event->mgesture.x / screen_zoom);
			lua_pushnumber(L, event->mgesture.y / screen_zoom);
			lua_pushnumber(L, event->mgesture.dTheta);
			lua_pushnumber(L, event->mgesture.dDist);
			docall(L, 6, 0);
		}
		return TRUE;
	case SDL_JOYAXISMOTION:
		if (current_mousehandler != LUA_NOREF)
		{
			float v = (float)event->jaxis.value / 32770;
			if (v > -JOY_DEADZONE && v < JOY_DEADZONE) return FALSE;
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_mousehandler);
			lua_pushstring(L, "receiveJoyAxis");
			lua_gettable(L, -2);
			lua_remove(L, -2);
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_mousehandler);
			lua_pushnumber(L, event->jaxis.axis);
			lua_pushnumber(L, MIN(1, MAX(-1, v)));
			docall(L, 3, 0);
		}
		return TRUE;
	case SDL_JOYBALLMOTION:
		if (current_mousehandler != LUA_NOREF)
		{
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_mousehandler);
			lua_pushstring(L, "receiveJoyBall");
			lua_gettable(L, -2);
			lua_remove(L, -2);
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_mousehandler);
			lua_pushnumber(L, event->jball.ball);
			lua_pushnumber(L, event->jball.xrel);
			lua_pushnumber(L, event->jball.yrel);
			docall(L, 4, 0);
		}
		return TRUE;
	case SDL_JOYHATMOTION:
		if (current_mousehandler != LUA_NOREF)
		{
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_mousehandler);
			lua_pushstring(L, "receiveJoyHat");
			lua_gettable(L, -2);
			lua_remove(L, -2);
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_mousehandler);
			lua_pushnumber(L, event->jhat.hat);
			switch (event->jhat.value) {
				case SDL_HAT_UP: lua_pushnumber(L, 8); break;
				case SDL_HAT_DOWN: lua_pushnumber(L, 2); break;
				case SDL_HAT_LEFT: lua_pushnumber(L, 4); break;
				case SDL_HAT_RIGHT: lua_pushnumber(L, 6); break;
				case SDL_HAT_LEFTUP: lua_pushnumber(L, 7); break;
				case SDL_HAT_LEFTDOWN: lua_pushnumber(L, 1); break;
				case SDL_HAT_RIGHTUP: lua_pushnumber(L, 9); break;
				case SDL_HAT_RIGHTDOWN: lua_pushnumber(L, 3); break;
			}
			docall(L, 3, 0);
		}
		return TRUE;
	case SDL_JOYBUTTONDOWN:
	case SDL_JOYBUTTONUP:
		if (current_mousehandler != LUA_NOREF)
		{
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_keyhandler);
			lua_pushstring(L, "receiveJoyButton");
			lua_gettable(L, -2);
			lua_remove(L, -2);
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_keyhandler);
			lua_pushnumber(L, event->jbutton.button);
			lua_pushboolean(L, event->jbutton.state == SDL_RELEASED ? TRUE : FALSE);
			docall(L, 3, 0);
		}
		return TRUE;
	}
	return FALSE;
}

// redraw the screen and update game logics, if any
void on_tick()
{
	static int Frames = 0;
	static int T0     = 0;

	if (current_game != LUA_NOREF)
	{
		lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
		lua_pushstring(L, "tick");
		lua_gettable(L, -2);
		lua_remove(L, -2);
		lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
		docall(L, 1, 1);
		tickPaused = lua_toboolean(L, -1);
		lua_pop(L, 1);
	}

	/* Gather our frames per second */
	Frames++;
	{
		int t = SDL_GetTicks();
		if (t - T0 >= 10000) {
			float seconds = (t - T0) / 1000.0;
			float fps = Frames / seconds;
//			printf("%d ticks  in %g seconds = %g TPS\n", Frames, seconds, fps);
			T0 = t;
			Frames = 0;
		}
	}
}

void call_draw(int nb_keyframes)
{
	if (draw_waiting(L)) return;

	if (nb_keyframes > 30) nb_keyframes = 30;

	// Notify the particles threads that there are new keyframes
	if (!anims_paused) thread_particle_new_keyframes(nb_keyframes);

	if (current_game != LUA_NOREF)
	{
		lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
		lua_pushstring(L, "display");
		lua_gettable(L, -2);
		lua_remove(L, -2);
		lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
		lua_pushnumber(L, (nb_keyframes < 0) ? 0 : nb_keyframes);
		docall(L, 2, 0);
	}

	/* Mouse pointer */
	if (mouse_drag_tex)
	{
		float texcoords[2*4] = {
			0, 0,
			0, 1,
			1, 1,
			1, 0,
		};
		float colors[4*4] = {
			1, 1, 1, 0.6f,
			1, 1, 1, 0.6f,
			1, 1, 1, 0.6f,
			1, 1, 1, 0.6f,
		};
		int x = mousex;
		int y = mousey;
		int w = mouse_drag_w / 2;
		int h = mouse_drag_h / 2;
		rhi_bind_texture(0, (RhiTex)mouse_drag_tex, false);
		float vertices[2*4] = {
			(float)(x - w), (float)(y - h),
			(float)(x - w), (float)(y + h),
			(float)(x + w), (float)(y + h),
			(float)(x + w), (float)(y - h),
		};
		rhi_draw_arrays(RHI_PRIM_QUADS, 2, vertices, texcoords, NULL, colors, 4);
	}
}

long total_keyframes = 0;
redraw_type_t current_redraw_type = redraw_type_normal;
static Uint64 s_perf_freq = 0;
static Uint64 s_next_frame_pc = 0;
static Uint64 s_last_redraw_pc = 0;

void on_redraw()
{
	static float nb_keyframes_acc = 0.0f;

	if (!s_perf_freq) s_perf_freq = SDL_GetPerformanceFrequency();
	Uint64 now_pc = SDL_GetPerformanceCounter();
	float dt = 1.0f / 30.0f;
	if (s_last_redraw_pc != 0 && s_perf_freq > 0) {
		dt = (float)((double)(now_pc - s_last_redraw_pc) / (double)s_perf_freq);
	}
	s_last_redraw_pc = now_pc;

	if (is_waiting()) {
		dt = 0.0f;
		nb_keyframes_acc = 0.0f;
	} else {
		int t = SDL_GetTicks();
		if (!anims_paused) cur_frame_tick = t - frame_tick_paused_time;
		/* Clamp monotonic dt to prevent runaway catchup after window drag / alt-tab */
		float max_dt = 3.0f / 30.0f;
		if (dt < 0.0f) dt = 0.0f;
		if (dt > max_dt) dt = max_dt;
	}

	rhi_begin_frame();
	rhi_clear(true, true);
	rhi_load_identity();

	nb_keyframes_acc += dt * 30.0f;
	int step_kf = (int)floorf(nb_keyframes_acc);
	if (step_kf > 3) step_kf = 3;
	nb_keyframes_acc -= (float)step_kf;
	total_keyframes += step_kf;
	call_draw(step_kf);

	if (window && !s_win_shown) {
		SDL_ShowWindow(window);
		s_win_shown = TRUE;
	}
	te4_sync_ime_state(L);

	switch (current_redraw_type)
	{
	case redraw_type_user_screenshot:
	case redraw_type_savefile_screenshot:
		rhi_end_frame(false);
		break;
	default:
		if (g_dump_frame_path && !g_dump_frame_done && current_game != LUA_NOREF && !is_waiting()) {
			g_dump_frame_counter++;
			if (g_dump_frame_counter >= 45) {
				g_dump_frame_done = TRUE;
				te4_dump_screen_png(g_dump_frame_path, g_drawable_w, g_drawable_h);
			}
		}
		rhi_end_frame(true);
		break;
	}

#ifdef STEAM_TE4
	if (!no_steam) te4_steam_callbacks();
#endif
#ifdef DISCORD_TE4
	extern void te4_discord_update();
	te4_discord_update();
#endif
	if (te4_web_update) te4_web_update(L);
}

void redraw_now(redraw_type_t rtype)
{
	bool changed_gamma = FALSE;
	if (rtype == redraw_type_savefile_screenshot)
	{
		if (current_game != LUA_NOREF)
		{
			// current_game:setFullscreenShaderGamma(1)
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
			lua_pushstring(L, "setFullscreenShaderGamma");
			lua_gettable(L, -2);
			lua_remove(L, -2);
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
			lua_pushnumber(L, 1);
			docall(L, 2, 0);
			changed_gamma = TRUE;
		}
	}

	current_redraw_type = rtype;
	on_redraw();

	if (changed_gamma)
	{
		// current_game:setFullscreenShaderGamma(gamma_correction)
		lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
		lua_pushstring(L, "setFullscreenShaderGamma");
		lua_gettable(L, -2);
		lua_remove(L, -2);
		lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
		lua_pushnumber(L, gamma_correction);
		docall(L, 2, 0);
	}
}

redraw_type_t get_current_redraw_type()
{
	return current_redraw_type;
}

void pass_command_args(int argc, char *argv[])
{
	int i;

	if (current_game != LUA_NOREF)
	{
		lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
		lua_pushstring(L, "commandLineArgs");
		lua_gettable(L, -2);
		lua_remove(L, -2);
		lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
		lua_newtable(L);

		for (i = 1; i <= argc; i++)
		{
			lua_pushnumber(L, i);
			lua_pushstring(L, argv[i]);
			lua_settable(L, -3);
		}
		docall(L, 2, 0);
	}
}

Uint32 redraw_timer(Uint32 interval, void *param)
{
	SDL_Event event;
	SDL_UserEvent userevent;

	/* In this example, our callback pushes an SDL_USEREVENT event
	 into the queue, and causes ourself to be called again at the
	 same interval: */

	userevent.type = SDL_USEREVENT;
	userevent.code = 0;
	userevent.data1 = NULL;
	userevent.data2 = NULL;

	event.type = SDL_USEREVENT;
	event.user = userevent;

	// Grab the rendering lock and see if a redraw should be requested.
	SDL_mutexP(renderingLock);
	// If there is no redraw pending, request one.  Otherwise, ignore.
	if (!redraw_pending && isActive) {
		SDL_PushEvent(&event);
		redraw_pending = 1;
	}
	SDL_mutexV(renderingLock);

	return(interval);
}

Uint32 realtime_timer(Uint32 interval, void *param)
{
	SDL_Event event;
	SDL_UserEvent userevent;

	/* In this example, our callback pushes an SDL_USEREVENT event
	 into the queue, and causes ourself to be called again at the
	 same interval: */

	userevent.type = SDL_USEREVENT;
	userevent.code = 2;
	userevent.data1 = NULL;
	userevent.data2 = NULL;

	event.type = SDL_USEREVENT;
	event.user = userevent;

	// Grab the realtime lock and see if a tick should be requested.
	SDL_mutexP(realtimeLock);
	// If there is no realtime tick pending, request one.  Otherwise, ignore.
	if (!realtime_pending && isActive) {
		SDL_PushEvent(&event);
		realtime_pending = 1;
	}
	SDL_mutexV(realtimeLock);

	return(interval);
}

// Calls the lua music callback
void on_music_stop()
{
	if (current_game != LUA_NOREF)
	{
		lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
		lua_pushstring(L, "onMusicStop");
		lua_gettable(L, -2);
		lua_remove(L, -2);
		if (lua_isfunction(L, -1))
		{
			lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
			docall(L, 1, 0);
		}
		else
			lua_pop(L, 1);
	}
}

// Setup realtime
void setupRealtime(float freq)
{
	SDL_mutexP(realtimeLock);

	if (!freq)
	{
		if (realtime_timer_id) SDL_RemoveTimer(realtime_timer_id);
		realtime_timer_id = 0;
		printf("[ENGINE] Switching to turn based\n");
	}
	else
	{
		float interval = 1000 / freq;
		if (realtime_timer_id) SDL_RemoveTimer(realtime_timer_id);
		realtime_timer_id = SDL_AddTimer((int)interval, realtime_timer, NULL);
		printf("[ENGINE] Switching to realtime, interval %d ms\n", (int)interval);
	}
	
	SDL_mutexV(realtimeLock);
	
}

void setupDisplayTimer(int fps)
{
	if (g_override_fps > 0 && !g_minimized && g_focused) fps = g_override_fps;
	if (fps < 1) fps = 1;
	requested_fps = fps;
	if (!s_perf_freq) s_perf_freq = SDL_GetPerformanceFrequency();
	s_next_frame_pc = SDL_GetPerformanceCounter();
	printf("[ENGINE] Setting requested FPS to %d (%d ms)\n", fps, 1000 / fps);
}


int initGL()
{
	rhi_set_clear_color(0.0f, 0.0f, 0.0f, 1.0f);
	rhi_set_blend(RHI_BLEND_ALPHA);
	return TRUE;
}

int resizeWindow(int width, int height)
{
	initGL();
	if (height == 0) height = 1;
	rhi_resize(width, height);
	rhi_set_viewport(0, 0, width, height);
	rhi_matrix_mode(RHI_MATRIX_PROJECTION);
	rhi_load_identity();
	rhi_ortho(0, width / screen_zoom, height / screen_zoom, 0, -1001, 1001);
	rhi_matrix_mode(RHI_MATRIX_MODELVIEW);
	rhi_load_identity();
	max_texture_size = rhi_get_max_texture_size();
	printf("RHI max texture size: %d\n", max_texture_size);
	return TRUE;
}

/* In-place borderless/fullscreen toggle never requires destroying the window or GPU context */
extern bool resizeNeedsNewWindow(int w, int h, bool fullscreen, bool borderless)
{
	(void)w; (void)h; (void)fullscreen; (void)borderless;
	return FALSE;
}

/* @see main.h#do_move */
void do_move(int w, int h) {
	/* Save the origin in case a window needs to be remade later. */
	if (!ignore_window_change_pos) {
		start_xpos = w;
		start_ypos = h;
	} else {
		// w = start_xpos;
		h = start_ypos;
	}

	/* Can't move a fullscreen SDL window in one go.*/
	if (is_fullscreen) {
		/* Drop out of fullscreen so we can move the window. */
		SDL_SetWindowFullscreen(window, SDL_FALSE);

	}

	/* Move the window */
	SDL_SetWindowPosition(window, w, h);

	/* Jump back into fullscreen if necessary */
	if (is_fullscreen) {
		if (!SDL_SetWindowFullscreen(window, SDL_WINDOW_FULLSCREEN_DESKTOP)) {
			is_fullscreen = SDL_TRUE;
		} else {
			printf("[DO MOVE] Unable to return window to fullscreen mode: %s\n", SDL_GetError());
			SDL_ClearError();
		}
	}

}

/* @see main.h#do_resize */
void do_resize(int w, int h, bool fullscreen, bool borderless, float zoom)
{
	/* Temporary width, height (since SDL might reject our resize) */
	int aw, ah;
	int mustPushEvent = 0;
	int mustCreateIconSurface = 0;
	SDL_Event fsEvent;

	screen_zoom = zoom;

	printf("[DO RESIZE] Requested: %dx%d (%d, %d); zoom %d%%\n", w, h, fullscreen, borderless, (int)(zoom * 100));

	/* See if we need to reinitialize the window */
	if (resizeNeedsNewWindow(w, h, fullscreen, borderless)) {
		/* Destroy the current window */
		SDL_GL_DeleteContext(maincontext);
		SDL_DestroyWindow(window);
		maincontext = 0;
		window = 0;
		/* Clean up the old window icon */
		SDL_FreeSurface(windowIconSurface);
		windowIconSurface = 0;
		/* Signal a new icon needs to be created. */
		mustCreateIconSurface = 1;
	}

	/* If there is no current window, we have to make one and initialize */
	if (!window) {
		Uint32 win_flags = SDL_WINDOW_HIDDEN | SDL_WINDOW_ALLOW_HIGHDPI
				| (!borderless && !fullscreen ? SDL_WINDOW_RESIZABLE : 0)
				| (fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0)
				| (borderless ? SDL_WINDOW_BORDERLESS : 0);
		if (g_req_backend == RHI_BACKEND_VULKAN || g_req_backend == RHI_BACKEND_AUTO) {
			win_flags |= SDL_WINDOW_VULKAN;
		} else {
			win_flags |= SDL_WINDOW_OPENGL;
		}
		window = SDL_CreateWindow("TE4",
				(start_xpos == -1) ? SDL_WINDOWPOS_CENTERED : start_xpos,
				(start_ypos == -1) ? SDL_WINDOWPOS_CENTERED : start_ypos, w, h, win_flags);
		if (window == NULL && (win_flags & SDL_WINDOW_VULKAN)) {
			win_flags = (win_flags & ~SDL_WINDOW_VULKAN) | SDL_WINDOW_OPENGL;
			g_req_backend = RHI_BACKEND_OPENGL;
			window = SDL_CreateWindow("TE4",
					(start_xpos == -1) ? SDL_WINDOWPOS_CENTERED : start_xpos,
					(start_ypos == -1) ? SDL_WINDOWPOS_CENTERED : start_ypos, w, h, win_flags);
		}
		if (window == NULL) {
			printf("error opening screen: %s\n", SDL_GetError());
			exit(1);
		}
		is_fullscreen = fullscreen;
		is_borderless = borderless;
		if (!rhi_init(window, g_req_backend, g_vsync, g_vk_validation)) {
			/* Fallback: recreate as GL window if VK window couldn't init GL context */
			SDL_DestroyWindow(window);
			win_flags = (win_flags & ~SDL_WINDOW_VULKAN) | SDL_WINDOW_OPENGL;
			window = SDL_CreateWindow("TE4",
					(start_xpos == -1) ? SDL_WINDOWPOS_CENTERED : start_xpos,
					(start_ypos == -1) ? SDL_WINDOWPOS_CENTERED : start_ypos, w, h, win_flags);
			if (!window || !rhi_init(window, RHI_BACKEND_OPENGL, g_vsync, false)) {
				printf("Fatal: unable to initialize any RHI backend\n");
				exit(1);
			}
		}

		windowIconSurface = IMG_Load_RW(PHYSFSRWOPS_openRead(WINDOW_ICON_PATH), TRUE);
		if (windowIconSurface) SDL_SetWindowIcon(window, windowIconSurface);

#ifdef SELFEXE_WINDOWS
		te4_apply_win32_dark_titlebar(window);
#endif
		te4_sync_ime_state(L);
	} else {
		/* In-place transition: never destroy window or GL/VK context */
		if (fullscreen != is_fullscreen) {
			if (!SDL_SetWindowFullscreen(window, fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0)) {
				is_fullscreen = fullscreen;
			} else {
				printf("[DO RESIZE] Unable to switch fullscreen mode: %s\n", SDL_GetError());
				SDL_ClearError();
			}
		}
		if (!is_fullscreen) {
			if (borderless != is_borderless) {
				SDL_SetWindowBordered(window, borderless ? SDL_FALSE : SDL_TRUE);
				SDL_SetWindowResizable(window, borderless ? SDL_FALSE : SDL_TRUE);
				is_borderless = borderless;
			}
			SDL_SetWindowSize(window, w, h);
			if (borderless && start_xpos == -1 && start_ypos == -1) {
				SDL_DisplayMode dm;
				if (SDL_GetDesktopDisplayMode(0, &dm) == 0 && w == dm.w && h == dm.h) {
					SDL_SetWindowPosition(window, 0, 0);
				}
			}
		}
		if (!s_win_shown) {
			SDL_ShowWindow(window);
			s_win_shown = TRUE;
		}
	}

	/* Check and see if SDL honored our resize request */
	SDL_GetWindowSize(window, &aw, &ah);
	g_win_w = aw;
	g_win_h = ah;
	if (rhi_get_backend() == RHI_BACKEND_OPENGL) {
		SDL_GL_GetDrawableSize(window, &g_drawable_w, &g_drawable_h);
#ifdef TE4_ENABLE_VULKAN
	} else if (rhi_get_backend() == RHI_BACKEND_VULKAN) {
		SDL_Vulkan_GetDrawableSize(window, &g_drawable_w, &g_drawable_h);
#endif
	} else {
		g_drawable_w = aw;
		g_drawable_h = ah;
	}
	if (g_drawable_w <= 0 || g_drawable_h <= 0) {
		g_drawable_w = aw;
		g_drawable_h = ah;
	}
	{
		SDL_Rect ime_rect = { 0, g_win_h - 40, g_win_w, 40 };
		SDL_SetTextInputRect(&ime_rect);
	}
	printf("[DO RESIZE] Got: %dx%d (drawable %dx%d, fs=%d, borderless=%d)\n", aw, ah, g_drawable_w, g_drawable_h, is_fullscreen, is_borderless);
	resizeWindow(g_drawable_w, g_drawable_h);

}

void boot_lua(int state, bool rebooting, int argc, char *argv[])
{
	core_def->corenum = 0;

	if (state == 1)
	{
		const char *selfexe;

		/* When rebooting we destroy the lua state to free memory and we reset physfs */
		if (rebooting)
		{
			current_mousehandler = LUA_NOREF;
			current_keyhandler = LUA_NOREF;
			current_game = LUA_NOREF;
			lua_close(L);
			te4_img_cache_stop_prewarm();
			te4_img_cache_clear();
			PHYSFS_deinit();
		}

		/***************** Physfs Init *****************/
		PHYSFS_init(argv[0]);

		bool bootstrap_mounted = FALSE;
		selfexe = get_self_executable(argc, argv);
		if (selfexe && PHYSFS_mount(selfexe, "/", 1))
		{
		}
		else
		{
			printf("NO SELFEXE: bootstrapping from CWD\n");
			PHYSFS_mount("bootstrap", "/bootstrap", 1);
			bootstrap_mounted = TRUE;
		}

		/***************** Lua Init *****************/
		L = lua_open();  /* create state */
		luaL_openlibs(L);  /* open libraries */
		luaopen_physfs(L);
		luaopen_core(L);
		luaopen_fov(L);
		luaopen_socket_core(L);
		luaopen_mime_core(L);
		luaopen_struct(L);
		luaopen_profiler(L);
		luaopen_bit(L);
		luaopen_lpeg(L);
		luaopen_lxp(L);
		luaopen_md5_core(L);
		luaopen_map(L);
		luaopen_particles(L);
		luaopen_sound(L);
		luaopen_noise(L);
		luaopen_diamond_square(L);
		luaopen_shaders(L);
		luaopen_serial(L);
		luaopen_profile(L);
		luaopen_zlib(L);
		luaopen_bit(L);
		luaopen_wait(L);
		luaopen_wfc(L);

		physfs_reset_dir_allowed(L);

#ifdef STEAM_TE4
		if (!no_steam) te4_steam_lua_init(L);
#endif
#ifdef DISCORD_TE4
		extern int luaopen_discord(lua_State *L);
		luaopen_discord(L);
#endif
		printf("===top %d\n", lua_gettop(L));
//		exit(0);

		// Override "print" if requested
		if (no_debug)
		{
			lua_pushcfunction(L, noprint);
			lua_setglobal(L, "print");
		}

		// Make the uids repository
		lua_newtable(L);
		lua_setglobal(L, "__uids");

		// Tell the boostrapping code the selfexe path
		if (selfexe)
			lua_pushstring(L, selfexe);
		else
			lua_pushnil(L);
		lua_setglobal(L, "__SELFEXE");

		// Will be useful
#ifdef __APPLE__
		lua_pushboolean(L, TRUE);
		lua_setglobal(L, "__APPLE__");
#endif

		// Run bootstrapping
		TE4_PROF_BEGIN(_t_boot_lua);
		if (!luaL_loadfile(L, "/bootstrap/boot.lua"))
		{
			TE4_PROF_END(TE4_PROF_LUA_LOADFILE, _t_boot_lua);
			docall(L, 0, 0);
		}
		// Could not load bootstrap! Try to mount the engine from working directory as last resort
		else
		{
			lua_pop(L, 1);
			printf("WARNING: No bootstrap code found, defaulting to working directory for engine code!\n");
			PHYSFS_mount("game/thirdparty", "/", 1);
			PHYSFS_mount("game/", "/", 1);
			luaL_loadstring(L,
				"fs.setPathAllowed(fs.getRealPath('/addons/', true)) " \
				"if fs.getRealPath('/dlcs/') then fs.setPathAllowed(fs.getRealPath('/dlcs/', true)) end " \
				"fs.setPathAllowed(fs.getRealPath('/modules/', true)) "
			);
			lua_pcall(L, 0, 0, 0);
		}

		if (bootstrap_mounted) {
			PHYSFS_removeFromSearchPath("bootstrap");
		}

		if (te4_web_init) te4_web_init(L);

		// And run the lua engine pre init scripts
		if (!luaL_loadfile(L, "/loader/pre-init.lua"))
			docall(L, 0, 0);
		else
			lua_pop(L, 1);

		create_particles_thread();
	}
	else if (state == 2)
	{
		SDL_SetWindowTitle(window, "T-Engine4");

		// Now we can open lua lanes, the physfs paths are set and it can load it's lanes-keeper.lua file
		//		luaopen_lanes(L);

		printf("Running lua loader code...\n");

		// And run the lua engine scripts
		TE4_PROF_BEGIN(_t_init_lua);
		if (!luaL_loadfile(L, "/loader/init.lua"))
		{
			TE4_PROF_END(TE4_PROF_LUA_LOADFILE, _t_init_lua);
			if (core_def->reboot_engine) lua_pushstring(L, core_def->reboot_engine); else lua_pushnil(L);
			if (core_def->reboot_engine_version) lua_pushstring(L, core_def->reboot_engine_version); else lua_pushnil(L);
			if (core_def->reboot_module) lua_pushstring(L, core_def->reboot_module); else lua_pushnil(L);
			if (core_def->reboot_name) lua_pushstring(L, core_def->reboot_name); else lua_pushnil(L);
			lua_pushboolean(L, core_def->reboot_new);
			if (core_def->reboot_einfo) lua_pushstring(L, core_def->reboot_einfo); else lua_pushnil(L);
			docall(L, 6, 0);
		}
		else
		{
			lua_pop(L, 1);
		}
	}
}

// Update core to run
static void define_core(core_boot_type *core_def, const char *coretype, int id, const char *reboot_engine, const char *reboot_engine_version, const char *reboot_module, const char *reboot_name, int reboot_new, const char *reboot_einfo)
{
	if (core_def->coretype) free(core_def->coretype);
	if (core_def->reboot_engine) free(core_def->reboot_engine);
	if (core_def->reboot_engine_version) free(core_def->reboot_engine_version);
	if (core_def->reboot_module) free(core_def->reboot_module);
	if (core_def->reboot_name) free(core_def->reboot_name);
	if (core_def->reboot_einfo) free(core_def->reboot_einfo);

	core_def->corenum = id;
	core_def->coretype = coretype ? strdup(coretype) : NULL;
	core_def->reboot_engine = reboot_engine ? strdup(reboot_engine) : NULL;
	core_def->reboot_engine_version = reboot_engine_version ? strdup(reboot_engine_version) : NULL;
	core_def->reboot_module = reboot_module ? strdup(reboot_module) : NULL;
	core_def->reboot_name = reboot_name ? strdup(reboot_name) : NULL;
	core_def->reboot_einfo = reboot_einfo ? strdup(reboot_einfo) : NULL;
	core_def->reboot_new = reboot_new;
}

// Let some platforms use a different entry point
#ifdef USE_TENGINE_MAIN
#ifdef main
#undef main
#endif
#define main tengine_main
#endif

/* Cleans up a timer lock.  See function declaration for more info. */
void cleanupTimerLock(SDL_mutex *lock, SDL_TimerID *timer
	, int *timerFlag)
{
	// Grab the lock and start cleaning up
	SDL_mutexP(lock);
		// Cancel the timer (if it is running)
		if (*timer) SDL_RemoveTimer(*timer);
		*timer = 0;
		*timerFlag = -1;

	SDL_mutexV(lock);

	/*
	 * Need to get lock once more just in case a timer call was stuck waiting on
	 * the lock when we altered the variables.
	 */
	SDL_mutexP(lock);
	SDL_mutexV(lock);

	// Can now safely destroy the lock.
	SDL_DestroyMutex(lock);
}

/* Handles game idle transition.  See function declaration for more info. */
void handleIdleTransition(int goIdle)
{
	if (forbid_idle_mode) return;
	g_focused = !goIdle;
	if (goIdle) {
		if (requested_fps != requested_fps_idle) {
			requested_fps_idle_saved = requested_fps;
			setupDisplayTimer(g_minimized ? DEFAULT_MINIMIZED_FPS : requested_fps_idle);
		}
	} else if (requested_fps_idle_saved && (requested_fps != requested_fps_idle_saved)) {
		setupDisplayTimer(requested_fps_idle_saved);
	}
	if (current_game != LUA_NOREF)
	{
		lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
		lua_pushstring(L, "idling");
		lua_gettable(L, -2);
		lua_remove(L, -2);
		lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
		lua_pushboolean(L, !goIdle);
		docall(L, 2, 0);
	}
}

/**
 * Core entry point.
 */
int main(int argc, char *argv[])
{
	core_def = calloc(1, sizeof(core_boot_type));
	core_def->define = &define_core;
	core_def->define(core_def, "te4core", -1, NULL, NULL, NULL, NULL, 0, NULL);

	g_argc = argc;
	g_argv = argv;

	bool logtofile = FALSE;
	bool no_log = FALSE;
	bool is_zygote = FALSE;
	bool os_autoflush = FALSE;
	bool no_web = FALSE;
	bool profile_boot = FALSE;
	FILE *logfile = NULL;
	extern int requested_particle_threads;
	{
		const char *env_nolog = getenv("TE4_NO_LOG");
		if (env_nolog && atoi(env_nolog) != 0) no_log = TRUE;
		const char *env_prof = getenv("TE4_PROFILE_BOOT");
		if (env_prof && atoi(env_prof) != 0) profile_boot = TRUE;
		const char *env_fps = getenv("TE4_FPS");
		if (env_fps) {
			int v = atoi(env_fps);
			if (v >= 15 && v <= 500) g_override_fps = v;
		}
	}

	// Parse arguments
	int i;
	for (i = 1; i < argc; i++)
	{
		char *arg = argv[i];
		if (!strncmp(arg, "-M", 2)) core_def->reboot_module = strdup(arg+2);
		if (!strncmp(arg, "-u", 2)) core_def->reboot_name = strdup(arg+2);
		if (!strncmp(arg, "-E", 2)) core_def->reboot_einfo = strdup(arg+2);
		if (!strncmp(arg, "-n", 2)) core_def->reboot_new = 1;
		if (!strncmp(arg, "--flush-stdout", 14))
		{
			setvbuf(stdout, (char *) NULL, _IOLBF, 0);
#ifdef SELFEXE_WINDOWS
			os_autoflush = TRUE;
#endif
		}
		if (!strncmp(arg, "--no-debug", 10)) no_debug = TRUE;
		if (!strncmp(arg, "--no-log", 8)) no_log = TRUE;
		if (!strncmp(arg, "--particle-threads", 18) && i + 1 < argc) requested_particle_threads = atoi(argv[++i]);
		if (!strncmp(arg, "--xpos", 6)) start_xpos = strtol(argv[++i], NULL, 10);
		if (!strncmp(arg, "--ypos", 6)) start_ypos = strtol(argv[++i], NULL, 10);
		if (!strncmp(arg, "--ignore-window-change-pos", 26)) ignore_window_change_pos = TRUE;
		if (!strncmp(arg, "--safe-mode", 11)) safe_mode = TRUE;
		if (!strncmp(arg, "--home", 6)) override_home = strdup(argv[++i]);
		if (!strncmp(arg, "--no-steam", 10)) no_steam = TRUE;
		if (!strncmp(arg, "--type=zygote", 13)) is_zygote = TRUE;
		if (!strncmp(arg, "--type=renderer", 15)) is_zygote = TRUE;
		if (!strncmp(arg, "--no-sandbox", 12)) is_zygote = TRUE;
		if (!strncmp(arg, "--logtofile", 11)) logtofile = TRUE;
		if (!strncmp(arg, "--no-web", 8)) no_web = TRUE;
		if (!strncmp(arg, "--vsync", 7)) g_vsync = TRUE;
		if (!strncmp(arg, "--fps", 5) && i + 1 < argc) {
			int v = atoi(argv[++i]);
			if (v >= 15 && v <= 500) g_override_fps = v;
		}
		if (!strncmp(arg, "--vk-validation", 15)) g_vk_validation = TRUE;
		if (!strncmp(arg, "--dump-frame", 12) && i + 1 < argc) g_dump_frame_path = argv[++i];
		if (!strncmp(arg, "--renderer", 10) && i + 1 < argc) {
			const char *r = argv[++i];
			if (!strcmp(r, "vulkan") || !strcmp(r, "vk")) g_req_backend = RHI_BACKEND_VULKAN;
			else if (!strcmp(r, "opengl") || !strcmp(r, "gl")) g_req_backend = RHI_BACKEND_OPENGL;
			else g_req_backend = RHI_BACKEND_AUTO;
		}
		if (!strncmp(arg, "--profile-boot", 14)) profile_boot = TRUE;
	}
	te4_prof_init(profile_boot ? 1 : 0);

#ifdef SELFEXE_WINDOWS
	logtofile = TRUE;
#endif
	if (!is_zygote && logtofile) {
		if (no_log) {
#ifdef SELFEXE_WINDOWS
			logfile = freopen("NUL", "w", stdout);
#else
			logfile = freopen("/dev/null", "w", stdout);
#endif
		} else {
			logfile = freopen("te4_log.txt", "w", stdout);
			if (logfile) {
				if (os_autoflush) setvbuf(logfile, NULL, _IONBF, 2);
				else setvbuf(logfile, NULL, _IOFBF, 64 * 1024);
			}
#ifdef SELFEXE_WINDOWS
			SetUnhandledExceptionFilter(te4_unhandled_exception_filter);
#endif
		}
	}
	printf("[T-Engine4-Turbo] Optimized 1.7.6 engine build (zlib-ng + LuaJIT 2.0.5+ + NPOT zero-copy RHI + PhysFS cache)\n");
#ifdef SELFEXE_MACOSX
	if (!is_zygote) {
		const char *logname = "/tmp/te4_log.txt";
		logfile = freopen(logname, "w", stdout);
		if (os_autoflush) setlinebuf(logfile);
	}
#endif

	{
		TE4_PROF_BEGIN(_t_web);
		if (!no_web) te4_web_load();
		TE4_PROF_END(TE4_PROF_INIT_WEBCORE, _t_web);
	}

	// Initialize display lock for thread safety.
	renderingLock = SDL_CreateMutex();
	realtimeLock = SDL_CreateMutex();
	
	// Get cpu cores
	nb_cpus = get_number_cpus();
	printf("[CPU] Detected %d CPUs\n", nb_cpus);

#ifdef STEAM_TE4
	if (!no_steam) te4_steam_init();
#endif

	{
		TE4_PROF_BEGIN(_t_oal);
		init_openal();
		TE4_PROF_END(TE4_PROF_INIT_OPENAL, _t_oal);
	}

	// RNG init
	init_gen_rand(time(NULL));

	int vid_drv;
	for (vid_drv = 0; vid_drv < SDL_GetNumVideoDrivers(); vid_drv++)
	{
		printf("Available video driver: %s\n", SDL_GetVideoDriver(vid_drv));
	}

	// initialize engine and set up resolution and depth
	SDL_SetHint(SDL_HINT_IME_SHOW_UI, "1");
	SDL_SetHint(SDL_HINT_IME_INTERNAL_EDITING, "0");
#ifdef SELFEXE_WINDOWS
	SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
	SDL_SetHint(SDL_HINT_WINDOWS_DPI_SCALING, "0");
#endif
	Uint32 flags = SDL_INIT_TIMER | SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER;
	if (SDL_Init (flags) < 0) {
		printf("cannot initialize SDL: %s\n", SDL_GetError ());
		return 1;
	}

	if (SDL_VideoInit(NULL) != 0) {
		printf("Error initializing SDL video:  %s\n", SDL_GetError());
		return 2;
	}

	for (int j = 0; j < SDL_NumJoysticks(); j++) {
		if (SDL_IsGameController(j)) {
			gamecontroller = SDL_GameControllerOpen(j);
			if (gamecontroller) {
				printf("Found game controller: %s\n", SDL_GameControllerName(gamecontroller));
				break;
			}
		}
	}
	if (!gamecontroller && SDL_NumJoysticks() >= 1) {
		if ((gamepad = SDL_JoystickOpen(0))) {
			printf("Found joystick, enabling support\n");
		}
	}
#ifdef SELFEXE_WINDOWS
	pacer_init_win32();
#endif
	s_perf_freq = SDL_GetPerformanceFrequency();
	s_next_frame_pc = SDL_GetPerformanceCounter();

	// Filter events, to catch the quit event
	SDL_SetEventFilter(event_filter, NULL);

	{
		TE4_PROF_BEGIN(_t_boot_wall);
		te4_img_cache_init();
		te4_bc_cache_init();
		boot_lua(1, FALSE, argc, argv);

		TE4_PROF_BEGIN(_t_sdl_rhi);
		do_resize(WIDTH, HEIGHT, FALSE, FALSE, screen_zoom);
		TE4_PROF_END(TE4_PROF_INIT_SDL_WINDOW_RHI, _t_sdl_rhi);
		if (window == NULL) {
			printf("error opening window: %s\n", SDL_GetError());
			return 3;
		}

		SDL_SetWindowTitle(window, "T4Engine");
		TTF_Init();

		/* Sets up OpenGL double buffering */
		resizeWindow(WIDTH, HEIGHT);

		// Allow screensaver to work
		SDL_EnableScreenSaver();
		SDL_StartTextInput();

		// Get RHI capabilities
		multitexture_active = rhi_has_multitexture();
		shaders_active = rhi_has_shaders();
		fbo_active = rhi_has_fbo();
		if (safe_mode) {
			multitexture_active = FALSE;
			shaders_active = FALSE;
			fbo_active = FALSE;
			printf("Safe mode activated\n");
		}

//	setupDisplayTimer(30);
		init_blank_surface();

		boot_lua(2, FALSE, argc, argv);
		TE4_PROF_END(TE4_PROF_BOOT_MODULE_WALL, _t_boot_wall);
		te4_prof_dump("boot");
	}

	pass_command_args(argc, argv);

	// yes its duplicated I know
	init_blank_surface();

	SDL_Event event;
	while (!exit_engine)
	{
		if (!isActive) SDL_WaitEvent(NULL);

#ifdef SELFEXE_WINDOWS
		if (os_autoflush) _commit(_fileno(stdout));
#endif
#ifdef SELFEXE_MACOSX
		if (os_autoflush) fflush(stdout);
#endif
		/* handle the events in the queue */
		while (SDL_PollEvent(&event))
		{
			switch(event.type)
			{
			case SDL_WINDOWEVENT:
				switch (event.window.event)
				{
				case SDL_WINDOWEVENT_SIZE_CHANGED:
					SDL_GetWindowSize(window, &g_win_w, &g_win_h);
					if (rhi_get_backend() == RHI_BACKEND_OPENGL) {
						SDL_GL_GetDrawableSize(window, &g_drawable_w, &g_drawable_h);
#ifdef TE4_ENABLE_VULKAN
					} else if (rhi_get_backend() == RHI_BACKEND_VULKAN) {
						SDL_Vulkan_GetDrawableSize(window, &g_drawable_w, &g_drawable_h);
#endif
					} else {
						g_drawable_w = g_win_w; g_drawable_h = g_win_h;
					}
					if (g_drawable_w <= 0 || g_drawable_h <= 0) { g_drawable_w = g_win_w; g_drawable_h = g_win_h; }
					break;
				case SDL_WINDOWEVENT_RESIZED:
					/* Note: SDL can't resize a fullscreen window, so don't bother! */
					if (!is_fullscreen) {
						printf("SDL_WINDOWEVENT_RESIZED: %d x %d\n", event.window.data1, event.window.data2);
						do_resize(event.window.data1, event.window.data2, is_fullscreen, is_borderless, screen_zoom);
						if (current_game != LUA_NOREF)
						{
							lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
							lua_pushstring(L, "onResolutionChange");
							lua_gettable(L, -2);
							lua_remove(L, -2);
							lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
							docall(L, 1, 0);
						}
					} else {
						printf("SDL_WINDOWEVENT_RESIZED: ignored due to fullscreen\n");

					}
					break;
				case SDL_WINDOWEVENT_MOVED: {
					int x, y;
					/* Note: SDL can't resize a fullscreen window, so don't bother! */
					if (!is_fullscreen) {
						SDL_GetWindowPosition(window, &x, &y);
						printf("move %d x %d\n", x, y);
						if (current_game != LUA_NOREF)
						{
							lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
							lua_pushstring(L, "onWindowMoved");
							lua_gettable(L, -2);
							lua_remove(L, -2);
							lua_rawgeti(L, LUA_REGISTRYINDEX, current_game);
							lua_pushnumber(L, x);
							lua_pushnumber(L, y);
							docall(L, 3, 0);
						}
					} else {
						printf("SDL_WINDOWEVENT_MOVED: ignored due to fullscreen\n");
					}
					break;
				}
				case SDL_WINDOWEVENT_CLOSE:
					event.type = SDL_QUIT;
					SDL_PushEvent(&event);
					break;

				case SDL_WINDOWEVENT_SHOWN:
				case SDL_WINDOWEVENT_RESTORED:
					g_minimized = FALSE;
					SDL_SetModState(KMOD_NONE);
					handleIdleTransition(0);
					break;
				case SDL_WINDOWEVENT_FOCUS_GAINED:
					g_minimized = FALSE;
					SDL_SetModState(KMOD_NONE);
					handleIdleTransition(0);
					te4_sync_ime_state(L);
					break;

				case SDL_WINDOWEVENT_MINIMIZED:
					g_minimized = TRUE;
					SDL_SetModState(KMOD_NONE);
					if (!forbid_idle_mode) setupDisplayTimer(DEFAULT_MINIMIZED_FPS);
					break;
				case SDL_WINDOWEVENT_HIDDEN:
				case SDL_WINDOWEVENT_FOCUS_LOST:
					SDL_SetModState(KMOD_NONE);
					handleIdleTransition(1);
					break;
				default:
					break;

				}
				break;
			case SDL_QUIT:
				/* handle quit requests */
				exit_engine = TRUE;
				break;
			case SDL_USEREVENT:
				/* TODO: Enumerate user event codes */
				switch(event.user.code)
				{
				case 0:
					if (isActive) {
						current_redraw_type = redraw_type_normal;
						on_redraw();
						SDL_mutexP(renderingLock);
						redraw_pending = 0;
						SDL_mutexV(renderingLock);
					}
					break;

				case 1:
					on_music_stop();
					break;

				case 2:
					if (isActive) {
						on_tick();
						SDL_mutexP(realtimeLock);
						realtime_pending = 0;
						SDL_mutexV(realtimeLock);
					}
					break;

				default:
					break;
				}
				break;
			default:
				/* handle key presses */
				if (on_event(&event)) {
					tickPaused = FALSE;
				}
				break;
			}
		}

		/* draw the scene */
		// Note: since realtime_timer_id is accessed, have to lock first
		int doATick = 0;
		SDL_mutexP(realtimeLock);
			if (!realtime_timer_id && isActive && !tickPaused) {
				doATick = 1;
				realtime_pending = 1;
			}
		SDL_mutexV(realtimeLock);
		if (doATick) {
			on_tick();
			SDL_mutexP(realtimeLock);
			realtime_pending = 0;	
			SDL_mutexV(realtimeLock);
		}

		/* High-precision hybrid sleep+spin frame pacer & main-thread audio refill */
		music_poll();
		if (isActive && !exit_engine) {
			int target_fps = requested_fps > 0 ? requested_fps : 60;
			if (g_minimized && !forbid_idle_mode && target_fps > DEFAULT_MINIMIZED_FPS) target_fps = DEFAULT_MINIMIZED_FPS;
			Uint64 frame_ticks = s_perf_freq / (Uint64)target_fps;
			Uint64 now_pc = SDL_GetPerformanceCounter();
			if (now_pc >= s_next_frame_pc) {
				current_redraw_type = redraw_type_normal;
				on_redraw();
				s_next_frame_pc += frame_ticks;
				if (now_pc > s_next_frame_pc + frame_ticks) {
					s_next_frame_pc = now_pc + frame_ticks;
				}
			} else if (tickPaused) {
				int64_t rem_us = (int64_t)(((double)(s_next_frame_pc - now_pc) * 1000000.0) / (double)s_perf_freq);
#ifdef SELFEXE_WINDOWS
				if (rem_us > 1500) pacer_sleep_us(rem_us);
				else Sleep(0);
#else
				if (rem_us > 2000) SDL_Delay((Uint32)(rem_us / 1000 - 1));
#endif
			}
		}

		/* Reboot the lua engine */
		if (core_def->corenum)
		{
			// Just reboot the lua VM
			if (core_def->corenum == TE4CORE_VERSION)
			{
				tickPaused = FALSE;
				setupRealtime(0);
				TE4_PROF_BEGIN(_t_reboot_wall);
				boot_lua(1, TRUE, argc, argv);
				boot_lua(2, TRUE, argc, argv);
				TE4_PROF_END(TE4_PROF_TOME_LOAD_WALL, _t_reboot_wall);
				te4_prof_dump("reboot");
			}
			// Clean up and tell the runner to run a different core
			else
			{
				lua_close(L);
				free_particles_thread();
				free_profile_thread();
				te4_img_cache_stop_prewarm();
				PHYSFS_deinit();
				break;
			}
		}
	}

	// Clean up locks.
	printf("Cleaning up!\n");
	cleanupTimerLock(renderingLock, &display_timer_id, &redraw_pending);
	cleanupTimerLock(realtimeLock, &realtime_timer_id, &realtime_pending);
	
	printf("Terminating!\n");
	te4_web_terminate();
	printf("Webcore shutdown complete\n");
	// Restore default gamma on exit.
	if (desktop_gamma_set) SDL_SetWindowBrightness(window, desktop_gamma);
//	SDL_Quit();
	printf("SDL shutdown complete\n");
	rhi_shutdown();
	deinit_openal();
	printf("OpenAL shutdown complete\n");
	te4_img_cache_stop_prewarm();
	te4_img_cache_dump_stats();
	te4_bc_cache_dump_stats();
	printf("Thanks for having fun!\n");
	te4_prof_dump("exit");

#ifdef SELFEXE_WINDOWS
	fflush(stdout);
	TerminateProcess( GetCurrentProcess(),0);
	fclose(stdout);
#endif
#ifdef SELFEXE_MACOSX
	fclose(stdout);
#endif
}
