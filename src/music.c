/*
 audio.c, part of the Pipmak Game Engine
 Copyright (c) 2006-2007 Christian Walther

 Modified for:
 TE4 - T-Engine 4 Turbo (single-threaded OpenAL-Soft + WASAPI hotplug)
 Copyright (C) 2009 - 2018 Nicolas Casalini

 This program is free software; you can redistribute it and/or modify
 it under the terms of the GNU General Public License as published by
 the Free Software Foundation; either version 2 of the License, or
 (at your option) any later version.
*/

#include "music.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <AL/alext.h>
#include "tSDL.h"
#include "physfs.h"
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "auxiliar.h"

#ifdef _WIN32
#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#endif

#ifndef ALC_CONNECTED
#define ALC_CONNECTED 0x313
#endif

static ALCdevice *audioDevice = NULL;
static ALCcontext *audioContext = NULL;
static LPALCREOPENDEVICESOFT pfn_alcReopenDeviceSOFT = NULL;
static Sound *s_streams = NULL;
static unsigned char *s_stream_buf = NULL;
#define STREAMING_BUFFER_SIZE (1 * 2 * 2 * 44100)

static Uint32 s_last_device_check_ms = 0;
static Uint32 s_reopen_backoff_ms = 250;
static Uint32 s_next_reopen_ms = 0;

#ifdef _WIN32
static volatile LONG g_audio_default_changed = 0;
static bool s_com_inited_here = FALSE;
static IMMDeviceEnumerator *s_mm_enum = NULL;

typedef struct TE4NotifyClient {
	IMMNotificationClient iface;
	volatile LONG refcount;
} TE4NotifyClient;

static HRESULT STDMETHODCALLTYPE nc_QueryInterface(IMMNotificationClient *This, REFIID riid, void **ppv) {
	if (!ppv) return E_POINTER;
	if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IMMNotificationClient)) {
		*ppv = This;
		InterlockedIncrement(&((TE4NotifyClient *)This)->refcount);
		return S_OK;
	}
	*ppv = NULL;
	return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE nc_AddRef(IMMNotificationClient *This) {
	return (ULONG)InterlockedIncrement(&((TE4NotifyClient *)This)->refcount);
}

static ULONG STDMETHODCALLTYPE nc_Release(IMMNotificationClient *This) {
	ULONG r = (ULONG)InterlockedDecrement(&((TE4NotifyClient *)This)->refcount);
	if (r == 0) free(This);
	return r;
}

static HRESULT STDMETHODCALLTYPE nc_OnDeviceStateChanged(IMMNotificationClient *This, LPCWSTR pwstrDeviceId, DWORD dwNewState) {
	(void)This; (void)pwstrDeviceId; (void)dwNewState;
	return S_OK;
}

static HRESULT STDMETHODCALLTYPE nc_OnDeviceAdded(IMMNotificationClient *This, LPCWSTR pwstrDeviceId) {
	(void)This; (void)pwstrDeviceId;
	return S_OK;
}

static HRESULT STDMETHODCALLTYPE nc_OnDeviceRemoved(IMMNotificationClient *This, LPCWSTR pwstrDeviceId) {
	(void)This; (void)pwstrDeviceId;
	return S_OK;
}

static HRESULT STDMETHODCALLTYPE nc_OnDefaultDeviceChanged(IMMNotificationClient *This, EDataFlow flow, ERole role, LPCWSTR pwstrDefaultDeviceId) {
	(void)This; (void)pwstrDefaultDeviceId;
	if (flow == eRender && (role == eConsole || role == eMultimedia)) {
		InterlockedExchange(&g_audio_default_changed, 1);
	}
	return S_OK;
}

static HRESULT STDMETHODCALLTYPE nc_OnPropertyValueChanged(IMMNotificationClient *This, LPCWSTR pwstrDeviceId, const PROPERTYKEY key) {
	(void)This; (void)pwstrDeviceId; (void)key;
	return S_OK;
}

static IMMNotificationClientVtbl g_nc_vtbl = {
	nc_QueryInterface,
	nc_AddRef,
	nc_Release,
	nc_OnDeviceStateChanged,
	nc_OnDeviceAdded,
	nc_OnDeviceRemoved,
	nc_OnDefaultDeviceChanged,
	nc_OnPropertyValueChanged
};

static TE4NotifyClient *s_nc_client = NULL;

static void hotplug_register_win32(void) {
	HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
	if (hr == S_OK || hr == S_FALSE) {
		s_com_inited_here = TRUE;
	} else if (hr == RPC_E_CHANGED_MODE) {
		s_com_inited_here = FALSE;
	} else {
		return;
	}
	hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &IID_IMMDeviceEnumerator, (void **)&s_mm_enum);
	if (FAILED(hr) || !s_mm_enum) {
		s_mm_enum = NULL;
		if (s_com_inited_here) { CoUninitialize(); s_com_inited_here = FALSE; }
		return;
	}
	s_nc_client = (TE4NotifyClient *)calloc(1, sizeof(TE4NotifyClient));
	if (!s_nc_client) {
		IMMDeviceEnumerator_Release(s_mm_enum);
		s_mm_enum = NULL;
		if (s_com_inited_here) { CoUninitialize(); s_com_inited_here = FALSE; }
		return;
	}
	s_nc_client->iface.lpVtbl = &g_nc_vtbl;
	s_nc_client->refcount = 1;
	hr = IMMDeviceEnumerator_RegisterEndpointNotificationCallback(s_mm_enum, &s_nc_client->iface);
	if (FAILED(hr)) {
		nc_Release(&s_nc_client->iface);
		s_nc_client = NULL;
		IMMDeviceEnumerator_Release(s_mm_enum);
		s_mm_enum = NULL;
		if (s_com_inited_here) { CoUninitialize(); s_com_inited_here = FALSE; }
	}
}

static void hotplug_unregister_win32(void) {
	if (s_mm_enum && s_nc_client) {
		IMMDeviceEnumerator_UnregisterEndpointNotificationCallback(s_mm_enum, &s_nc_client->iface);
	}
	if (s_nc_client) {
		nc_Release(&s_nc_client->iface);
		s_nc_client = NULL;
	}
	if (s_mm_enum) {
		IMMDeviceEnumerator_Release(s_mm_enum);
		s_mm_enum = NULL;
	}
	if (s_com_inited_here) {
		CoUninitialize();
		s_com_inited_here = FALSE;
	}
}
#endif /* _WIN32 */

static void stream_list_add(Sound *s) {
	s->next_stream = s_streams;
	s_streams = s;
}

static void stream_list_remove(Sound *s) {
	Sound **pp = &s_streams;
	while (*pp) {
		if (*pp == s) {
			*pp = s->next_stream;
			s->next_stream = NULL;
			return;
		}
		pp = &(*pp)->next_stream;
	}
}

static size_t physfsOvRead(void *ptr, size_t size, size_t nmemb, void *datasource) {
	PHYSFS_sint64 result = PHYSFS_read((PHYSFS_file *)datasource, ptr, (PHYSFS_uint32)size, (PHYSFS_uint32)nmemb);
	if (result < 0) return 0;
	return (size_t)result;
}

static int physfsOvSeek(void *datasource, ogg_int64_t offset, int whence) {
	PHYSFS_uint64 start = 0;
	if (whence == SEEK_CUR) start = PHYSFS_tell((PHYSFS_file *)datasource);
	else if (whence == SEEK_END) start = PHYSFS_fileLength((PHYSFS_file *)datasource);
	return (PHYSFS_seek((PHYSFS_file *)datasource, start + offset)) ? 0 : -1;
}

static int physfsOvClose(void *datasource) {
	PHYSFS_close((PHYSFS_file *)datasource);
	return 0;
}

static long physfsOvTell(void *datasource) {
	return (long)PHYSFS_tell((PHYSFS_file *)datasource);
}

static ov_callbacks physfsOvCallbacks = {
	physfsOvRead,
	physfsOvSeek,
	physfsOvClose,
	physfsOvTell
};

void openal_get_devices()
{
	char *defaultDevice = NULL;
	char *deviceList = NULL;

	if (alcIsExtensionPresent(NULL, (const ALCchar*)"ALC_ENUMERATION_EXT") == AL_TRUE) {
		deviceList = (char *)alcGetString(NULL, ALC_DEVICE_SPECIFIER);
		if (deviceList && strlen(deviceList)) {
			defaultDevice = (char *)alcGetString(NULL, ALC_DEFAULT_DEVICE_SPECIFIER);
			for (int numDevices = 0; numDevices < 16; numDevices++) {
				printf("OpenAL device available: %s (default %s)\n", deviceList, defaultDevice ? defaultDevice : "none");
				deviceList += strlen(deviceList);
				if (deviceList[0] == 0) {
					if (deviceList[1] == 0) break;
					deviceList++;
				}
			}
		}
	}
}

int init_openal() {
	audioDevice = alcOpenDevice(NULL);
	if (audioDevice == NULL) return 0;
	const ALCchar *devName = alcGetString(audioDevice, ALC_DEVICE_SPECIFIER);
	printf("OpenAL device opened: %s\n", devName ? devName : "default");
	audioContext = alcCreateContext(audioDevice, NULL);
	if (audioContext == NULL) {
		alcCloseDevice(audioDevice);
		audioDevice = NULL;
		return 0;
	}
	alcMakeContextCurrent(audioContext);
	alDistanceModel(AL_NONE);

	if (alcIsExtensionPresent(audioDevice, "ALC_SOFT_reopen_device") == AL_TRUE) {
		pfn_alcReopenDeviceSOFT = (LPALCREOPENDEVICESOFT)alcGetProcAddress(audioDevice, "alcReopenDeviceSOFT");
	}
#ifdef _WIN32
	hotplug_register_win32();
#endif
	s_last_device_check_ms = SDL_GetTicks();
	s_reopen_backoff_ms = 250;
	s_next_reopen_ms = 0;
	return 1;
}

void deinit_openal() {
#ifdef _WIN32
	hotplug_unregister_win32();
#endif
	s_streams = NULL;
	if (s_stream_buf) {
		free(s_stream_buf);
		s_stream_buf = NULL;
	}
	if (audioContext) {
		alcMakeContextCurrent(NULL);
		alcDestroyContext(audioContext);
		audioContext = NULL;
	}
	if (audioDevice) {
		alcCloseDevice(audioDevice);
		audioDevice = NULL;
	}
	pfn_alcReopenDeviceSOFT = NULL;
}

static int readSoundData(Sound *sound, ALvoid *data, ALsizei size) {
	int section, readBytes = 0, result;
	while ((ALsizei)readBytes < size) {
		result = ov_read(sound->vorbisFile, (char *)data + readBytes, size - readBytes,
		                 (SDL_BYTEORDER == SDL_BIG_ENDIAN) ? 1 : 0, 2, 1, &section);
		if (result == 0) {
			if (sound->loop) ov_raw_seek_lap(sound->vorbisFile, 0);
			else {
				sound->streaming_eof = 1;
				break;
			}
		}
		if (result < 0 && result != OV_HOLE) break;
		readBytes += result;
	}
	return readBytes;
}

static void stream_fill_initial(Sound *sound) {
	if (!sound->vorbisFile) return;
	if (!s_stream_buf) {
		s_stream_buf = (unsigned char *)malloc(STREAMING_BUFFER_SIZE);
		if (!s_stream_buf) return;
	}
	vorbis_info *info = ov_info(sound->vorbisFile, -1);
	if (!info) return;
	ALenum fmt = (info->channels > 1) ? AL_FORMAT_STEREO16 : AL_FORMAT_MONO16;
	sound->streaming_eof = 0;

	ALint queued = 0;
	alGetSourcei(sound->static_source, AL_BUFFERS_QUEUED, &queued);
	if (queued > 0) return;

	int n0 = readSoundData(sound, s_stream_buf, STREAMING_BUFFER_SIZE);
	if (n0 > 0) alBufferData(sound->buffers[0], fmt, s_stream_buf, n0, info->rate);
	int n1 = readSoundData(sound, s_stream_buf, STREAMING_BUFFER_SIZE);
	if (n1 > 0) alBufferData(sound->buffers[1], fmt, s_stream_buf, n1, info->rate);

	ALuint toQueue[2];
	ALsizei qcount = 0;
	if (n0 > 0) toQueue[qcount++] = sound->buffers[0];
	if (n1 > 0) toQueue[qcount++] = sound->buffers[1];
	if (qcount > 0) alSourceQueueBuffers(sound->static_source, qcount, toQueue);
}

static void stream_refill(Sound *sound) {
	if (!sound->vorbisFile || !sound->streaming_active) return;
	if (!s_stream_buf) {
		s_stream_buf = (unsigned char *)malloc(STREAMING_BUFFER_SIZE);
		if (!s_stream_buf) return;
	}
	vorbis_info *info = ov_info(sound->vorbisFile, -1);
	if (!info) return;
	ALenum fmt = (info->channels > 1) ? AL_FORMAT_STEREO16 : AL_FORMAT_MONO16;

	ALint processed = 0;
	alGetSourcei(sound->static_source, AL_BUFFERS_PROCESSED, &processed);
	while (processed-- > 0) {
		ALuint buffer = 0;
		alSourceUnqueueBuffers(sound->static_source, 1, &buffer);
		int readBytes = readSoundData(sound, s_stream_buf, STREAMING_BUFFER_SIZE);
		if (readBytes <= 0) {
			break;
		}
		alBufferData(buffer, fmt, s_stream_buf, readBytes, info->rate);
		alSourceQueueBuffers(sound->static_source, 1, &buffer);
	}

	ALint state = AL_STOPPED;
	alGetSourcei(sound->static_source, AL_SOURCE_STATE, &state);
	if (state != AL_PLAYING && state != AL_PAUSED && sound->streaming_eof) {
		sound->streaming_active = 0;
	}
}

/* Called on the main thread from main.c loop and wait.c hook */
void music_poll() {
	if (!audioDevice || !audioContext) return;

	Uint32 now = SDL_GetTicks();
	if ((Uint32)(now - s_last_device_check_ms) >= 250) {
		s_last_device_check_ms = now;
		bool need_reopen = FALSE;
		ALCint connected = ALC_TRUE;
		alcGetIntegerv(audioDevice, ALC_CONNECTED, 1, &connected);
		if (!connected) need_reopen = TRUE;
#ifdef _WIN32
		if (InterlockedExchange(&g_audio_default_changed, 0)) {
			need_reopen = TRUE;
		}
#endif
		if (need_reopen && pfn_alcReopenDeviceSOFT && now >= s_next_reopen_ms) {
			if (pfn_alcReopenDeviceSOFT(audioDevice, NULL, NULL)) {
				printf("[OpenAL] Reopened audio device (hotplug recovery)\n");
				s_reopen_backoff_ms = 250;
				s_next_reopen_ms = 0;
			} else {
				s_next_reopen_ms = now + s_reopen_backoff_ms;
				if (s_reopen_backoff_ms < 4000) s_reopen_backoff_ms *= 2;
			}
		}
	}

	for (Sound *s = s_streams; s != NULL; s = s->next_stream) {
		if (s->streaming_active) {
			stream_refill(s);
		}
	}
}

static int staticLoader(Sound *sound) {
	vorbis_info *info = ov_info(sound->vorbisFile, -1);
	int bufferSize = 2 * info->channels * (int)ov_pcm_total(sound->vorbisFile, -1);
	ALvoid *data = malloc(bufferSize);
	if (data == NULL) return 1;
	bufferSize = readSoundData(sound, data, bufferSize);
	alBufferData(sound->buffers[0], (info->channels > 1) ? AL_FORMAT_STEREO16 : AL_FORMAT_MONO16, data, bufferSize, info->rate);
	free(data);
	ov_clear(sound->vorbisFile);
	free(sound->vorbisFile);
	sound->vorbisFile = NULL;
	return 0;
}

static int loadsoundLua(lua_State *L) {
	PHYSFS_file *file;
	const char *s;

	luaL_checktype(L, 1, LUA_TSTRING);
	s = lua_tostring(L, 1);
	bool is_stream = lua_toboolean(L, 2);

	Sound *sound = (Sound *)lua_newuserdata(L, sizeof(Sound));
	auxiliar_setclass(L, "sound{buffer}", -1);
	sound->type = SOUND_STATIC;
	sound->loop = 0;
	sound->streaming_active = 0;
	sound->streaming_eof = 0;
	sound->next_stream = NULL;
	sound->vorbisFile = NULL;
	sound->static_source = 0;
	sound->path = (char *)malloc(strlen(s) + 1);
	if (sound->path == NULL) luaL_error(L, "out of memory");
	strcpy(sound->path, s);
	alGenBuffers(2, sound->buffers);
	sound->vorbisFile = (OggVorbis_File *)malloc(sizeof(OggVorbis_File));
	if (sound->vorbisFile == NULL) luaL_error(L, "out of memory");
	if ((file = PHYSFS_openRead(s)) == NULL) {
		free(sound->vorbisFile);
		sound->vorbisFile = NULL;
		luaL_error(L, "Error loading sound \"%s\": %s", s, PHYSFS_getLastError());
	}
	if (ov_open_callbacks(file, sound->vorbisFile, NULL, 0, physfsOvCallbacks) < 0) {
		free(sound->vorbisFile);
		sound->vorbisFile = NULL;
		PHYSFS_close(file);
		luaL_error(L, "Error loading sound \"%s\": not an Ogg Vorbis file", s);
	}

	if (ov_streams(sound->vorbisFile) > 1) {
		luaL_error(L, "Error loading sound \"%s\": Ogg files containing multiple logical bitstreams are not supported", s);
	}

	if (is_stream) {
		alGenSources(1, &sound->static_source);
		sound->type = SOUND_STREAMING;
		stream_list_add(sound);
		stream_fill_initial(sound);
	} else {
		staticLoader(sound);
	}

	return 1;
}

static int audio_enable(lua_State *L) {
	bool v = lua_toboolean(L, 1);
	alListenerf(AL_GAIN, v ? 1.0f : 0.0f);
	alListener3f(AL_POSITION, 0, 0, 0);
	alDistanceModel(AL_INVERSE_DISTANCE_CLAMPED);
	return 0;
}

const luaL_Reg soundlib[] = {
	{"load", loadsoundLua},
	{"enable", audio_enable},
	{NULL, NULL}
};

static int soundTostringLua(lua_State *L) {
	Sound *s = (Sound *)auxiliar_checkclass(L, "sound{buffer}", 1);
	lua_pushfstring(L, "sound \"%s\" : %s", s->path, (s->type == SOUND_STREAMING) ? "<stream>" : "<static>");
	return 1;
}

static int soundCollectLua(lua_State *L) {
	Sound *s = (Sound *)auxiliar_checkclass(L, "sound{buffer}", 1);

	if (s->type == SOUND_STREAMING) {
		s->streaming_active = 0;
		stream_list_remove(s);
		if (s->static_source) {
			alSourceStop(s->static_source);
			alSourcei(s->static_source, AL_BUFFER, AL_NONE);
			alDeleteSources(1, &s->static_source);
			s->static_source = 0;
		}
	}

	alDeleteBuffers(2, s->buffers);
	if (s->path != NULL) free(s->path);
	if (s->vorbisFile != NULL) {
		ov_clear(s->vorbisFile);
		free(s->vorbisFile);
		s->vorbisFile = NULL;
	}
	return 0;
}

static int sourceCollectLua(lua_State *L) {
	SoundSource *s = (SoundSource *)auxiliar_checkclass(L, "sound{source}", 1);
	if (!s->is_static_source) alDeleteSources(1, &s->source);
	luaL_unref(L, LUA_REGISTRYINDEX, s->sound_ref);
	return 0;
}

static int soundNewSource(lua_State *L) {
	Sound *s = (Sound *)auxiliar_checkclass(L, "sound{buffer}", 1);
	int ref = luaL_ref(L, LUA_REGISTRYINDEX);

	SoundSource *source = (SoundSource *)lua_newuserdata(L, sizeof(SoundSource));
	auxiliar_setclass(L, "sound{source}", -1);

	source->sound_ref = ref;
	source->sound = s;
	if (s->static_source) {
		source->source = s->static_source;
		source->is_static_source = TRUE;
	} else {
		alGenSources(1, &source->source);
		source->is_static_source = FALSE;
		alSourcei(source->source, AL_BUFFER, s->buffers[0]);
	}
	return 1;
}

static int soundPlayLua(lua_State *L) {
	SoundSource *s = (SoundSource *)auxiliar_checkclass(L, "sound{source}", 1);
	ALint state = AL_INITIAL;
	if (s->sound->type == SOUND_STREAMING) {
		alGetSourcei(s->source, AL_SOURCE_STATE, &state);
		switch (state) {
			case AL_PLAYING:
				alSourceStop(s->source);
				/* fallthrough */
			case AL_STOPPED:
				ov_raw_seek(s->sound->vorbisFile, 0);
				alSourcei(s->source, AL_BUFFER, AL_NONE);
				/* fallthrough */
			case AL_INITIAL:
			case AL_PAUSED:
				stream_fill_initial(s->sound);
				s->sound->streaming_active = 1;
				alSourcePlay(s->source);
				break;
		}
	} else {
		alSourcePlay(s->source);
	}
	return 0;
}

static int soundPauseLua(lua_State *L) {
	SoundSource *s = (SoundSource *)auxiliar_checkclass(L, "sound{source}", 1);
	alSourcePause(s->source);
	s->sound->streaming_active = 0;
	return 0;
}

static int soundStopLua(lua_State *L) {
	SoundSource *s = (SoundSource *)auxiliar_checkclass(L, "sound{source}", 1);
	alSourceStop(s->source);
	s->sound->streaming_active = 0;
	return 0;
}

static int soundLoopLua(lua_State *L) {
	SoundSource *s = (SoundSource *)auxiliar_checkclass(L, "sound{source}", 1);
	ALint old = 0;
	alGetSourcei(s->source, AL_LOOPING, &old);
	if (!lua_isnone(L, 2)) {
		if (s->sound->type == SOUND_STATIC) alSourcei(s->source, AL_LOOPING, lua_toboolean(L, 2));
		else s->sound->loop = lua_toboolean(L, 2);
	}
	lua_pushboolean(L, old);
	return 1;
}

static int soundVolumeLua(lua_State *L) {
	SoundSource *s = (SoundSource *)auxiliar_checkclass(L, "sound{source}", 1);
	ALfloat old = 1.0f, newv = (ALfloat)luaL_optnumber(L, 2, -2893.0);
	alGetSourcef(s->source, AL_GAIN, &old);
	if (newv != -2893.0f) alSourcef(s->source, AL_GAIN, newv);
	lua_pushnumber(L, old);
	return 1;
}

static int soundPitchLua(lua_State *L) {
	SoundSource *s = (SoundSource *)auxiliar_checkclass(L, "sound{source}", 1);
	ALfloat old = 1.0f, newv = (ALfloat)luaL_optnumber(L, 2, -2893.0);
	alGetSourcef(s->source, AL_PITCH, &old);
	if (newv != -2893.0f) alSourcef(s->source, AL_PITCH, newv);
	lua_pushnumber(L, old);
	return 1;
}

static int soundLocationLua(lua_State *L) {
	SoundSource *s = (SoundSource *)auxiliar_checkclass(L, "sound{source}", 1);
	ALfloat x = 0, y = 0, z = 0, nx = 0, ny = 0, nz = 0;
	float oldaz, oldel, newaz = 0, newel = 0;
	int choice;

	if (lua_isnoneornil(L, 2)) choice = 0;
	else if (lua_isboolean(L, 2) && !lua_toboolean(L, 2)) choice = 1;
	else if (!lua_isnumber(L, 4)) {
		newaz = (float)luaL_checknumber(L, 2) * (float)M_PI / 180.0f;
		newel = (float)luaL_checknumber(L, 3) * (float)M_PI / 180.0f;
		choice = 2;
	} else {
		nx = (ALfloat)luaL_checknumber(L, 2);
		ny = (ALfloat)luaL_checknumber(L, 3);
		nz = (ALfloat)luaL_checknumber(L, 4);
		choice = 3;
	}

	alGetSource3f(s->source, AL_POSITION, &x, &y, &z);
	if (x == 0 && y == 0 && z == 0) {
		lua_pushboolean(L, 0);
		lua_pushnil(L);
	} else {
		oldaz = (float)atan2(x, -z) / (float)M_PI * 180.0f;
		if (oldaz < 0) oldaz += 360.0f;
		oldel = (float)atan2(y, sqrt(x * x + z * z)) / (float)M_PI * 180.0f;
		lua_pushnumber(L, oldaz);
		lua_pushnumber(L, oldel);
	}

	if (choice == 1) alSource3f(s->source, AL_POSITION, 0, 0, 0);
	else if (choice == 2) alSource3f(s->source, AL_POSITION, cosf(newel) * sinf(newaz), sinf(newel), -cosf(newel) * cosf(newaz));
	else if (choice == 3) {
		alSource3f(s->source, AL_POSITION, nx, ny, nz);
		alSourcef(s->source, AL_MAX_DISTANCE, lua_isnumber(L, 5) ? (ALfloat)lua_tonumber(L, 5) : 10.0f);
	}
	return 2;
}

static int soundPlayingLua(lua_State *L) {
	SoundSource *s = (SoundSource *)auxiliar_checkclass(L, "sound{source}", 1);
	ALint i = AL_STOPPED;
	alGetSourcei(s->source, AL_SOURCE_STATE, &i);
	lua_pushboolean(L, (i == AL_PLAYING));
	return 1;
}

const luaL_Reg soundFuncs[] = {
	{"__tostring", soundTostringLua},
	{"__gc", soundCollectLua},
	{"use", soundNewSource},
	{NULL, NULL}
};

const luaL_Reg sourceFuncs[] = {
	{"__gc", sourceCollectLua},
	{"play", soundPlayLua},
	{"pause", soundPauseLua},
	{"stop", soundStopLua},
	{"loop", soundLoopLua},
	{"volume", soundVolumeLua},
	{"pitch", soundPitchLua},
	{"location", soundLocationLua},
	{"playing", soundPlayingLua},
	{NULL, NULL}
};

int luaopen_sound(lua_State *L)
{
	auxiliar_newclass(L, "sound{buffer}", soundFuncs);
	auxiliar_newclass(L, "sound{source}", sourceFuncs);
	luaL_openlib(L, "core.sound", soundlib, 0);
	lua_pop(L, 1);
	return 1;
}
