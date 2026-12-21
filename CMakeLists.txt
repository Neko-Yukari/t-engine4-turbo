cmake_minimum_required(VERSION 3.20)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "" FORCE)
if(POLICY CMP0079)
    cmake_policy(SET CMP0079 NEW)
endif()
if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()
project(t_engine4_turbo C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(TE4_ENABLE_DISCORD "Enable Discord RPC dynamic loader" ON)
option(TE4_ENABLE_STEAM_BRIDGE "Enable dynamic runtime loader for game-shipped te4-steam.dll" ON)
option(TE4_STATIC_OPENAL "Statically link OpenAL-Soft (WASAPI)" ON)
option(TE4_ENABLE_VULKAN "Enable native Vulkan 1.1 RHI backend with glslang shader transpiler" ON)
set(TE4_DEPS_DIR "" CACHE PATH "Optional local cache directory containing pre-cloned dependency sources")

include(FetchContent)

# Helper: use local TE4_DEPS_DIR/<name> if present, otherwise FetchContent from GitHub
macro(te4_declare_dep name repo tag)
    if(TE4_DEPS_DIR AND EXISTS "${TE4_DEPS_DIR}/${name}")
        FetchContent_Declare(${name}
            SOURCE_DIR "${TE4_DEPS_DIR}/${name}"
        )
    else()
        FetchContent_Declare(${name}
            GIT_REPOSITORY ${repo}
            GIT_TAG        ${tag}
            GIT_SHALLOW    TRUE
        )
    endif()
endmacro()

# Force 32-bit x86 under MinGW64 multilib (required for 100% drop-in compat with Steam 32-bit DLLs)
if(MINGW AND NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(STATUS "Tip: pass -DCMAKE_C_FLAGS=-m32 -DCMAKE_CXX_FLAGS=-m32 -DCMAKE_EXE_LINKER_FLAGS=-m32 for 32-bit drop-in build")
endif()

# ----------------------------------------------------------------------------
# 1. SIMD zlib-ng (ZLIB_COMPAT=ON) — replaces legacy 2012 zlib everywhere
# ----------------------------------------------------------------------------
set(ZLIB_COMPAT ON CACHE BOOL "" FORCE)
set(ZLIB_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(ZLIBNG_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(WITH_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)

te4_declare_dep(zlib-ng https://github.com/zlib-ng/zlib-ng.git 2.2.3)
FetchContent_MakeAvailable(zlib-ng)

# Expose zlib-ng compat headers & target so libpng / freetype / SDL2_image find it cleanly
set(ZLIB_FOUND TRUE CACHE BOOL "" FORCE)
set(ZLIB_LIBRARY zlib CACHE STRING "" FORCE)
set(ZLIB_LIBRARIES zlib CACHE STRING "" FORCE)
set(ZLIB_INCLUDE_DIR "${zlib-ng_BINARY_DIR}" CACHE PATH "" FORCE)
set(ZLIB_INCLUDE_DIRS "${zlib-ng_BINARY_DIR}" CACHE PATH "" FORCE)
if(NOT TARGET ZLIB::ZLIB)
    add_library(ZLIB::ZLIB ALIAS zlib)
endif()

# ----------------------------------------------------------------------------
# 2. libpng (linked against SIMD zlib-ng)
# ----------------------------------------------------------------------------
set(PNG_SHARED OFF CACHE BOOL "" FORCE)
set(PNG_STATIC ON CACHE BOOL "" FORCE)
set(PNG_FRAMEWORK OFF CACHE BOOL "" FORCE)
set(PNG_TESTS OFF CACHE BOOL "" FORCE)
set(PNG_TOOLS OFF CACHE BOOL "" FORCE)
set(PNG_BUILD_ZLIB OFF CACHE BOOL "" FORCE)
set(PNG_HARDWARE_OPTIMIZATIONS OFF CACHE BOOL "" FORCE)
set(ZLIB_ROOT "${zlib-ng_BINARY_DIR}" CACHE PATH "" FORCE)
te4_declare_dep(libpng https://github.com/pnggroup/libpng.git v1.6.44)
FetchContent_MakeAvailable(libpng)
target_include_directories(png_static PUBLIC "${zlib-ng_BINARY_DIR}" "${libpng_SOURCE_DIR}" "${libpng_BINARY_DIR}")
target_link_libraries(png_static PUBLIC zlib)
if(NOT TARGET PNG::PNG)
    add_library(PNG::PNG ALIAS png_static)
endif()
set(PNG_FOUND TRUE CACHE BOOL "" FORCE)
set(PNG_LIBRARY png_static CACHE STRING "" FORCE)
set(PNG_LIBRARIES png_static zlib CACHE STRING "" FORCE)
set(PNG_PNG_INCLUDE_DIR "${libpng_SOURCE_DIR}" CACHE PATH "" FORCE)
set(PNG_INCLUDE_DIRS "${libpng_SOURCE_DIR};${libpng_BINARY_DIR}" CACHE PATH "" FORCE)

# ----------------------------------------------------------------------------
# 3. Ogg + Vorbis (vorbisfile)
# ----------------------------------------------------------------------------
set(INSTALL_DOCS OFF CACHE BOOL "" FORCE)
set(INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
set(INSTALL_CMAKE_PACKAGE_MODULE OFF CACHE BOOL "" FORCE)
te4_declare_dep(ogg https://github.com/xiph/ogg.git v1.3.5)
FetchContent_MakeAvailable(ogg)
if(NOT TARGET Ogg::ogg)
    add_library(Ogg::ogg ALIAS ogg)
endif()
set(OGG_INCLUDE_DIR "${ogg_SOURCE_DIR}/include;${ogg_BINARY_DIR}/include" CACHE PATH "" FORCE)
set(OGG_LIBRARY ogg CACHE STRING "" FORCE)

te4_declare_dep(vorbis https://github.com/xiph/vorbis.git v1.3.7)
FetchContent_MakeAvailable(vorbis)

# ----------------------------------------------------------------------------
# 4. FreeType (linked against SIMD zlib-ng + libpng)
# ----------------------------------------------------------------------------
set(FT_DISABLE_ZLIB OFF CACHE BOOL "" FORCE)
set(FT_DISABLE_BZIP2 ON CACHE BOOL "" FORCE)
set(FT_DISABLE_PNG OFF CACHE BOOL "" FORCE)
set(FT_DISABLE_HARFBUZZ ON CACHE BOOL "" FORCE)
set(FT_DISABLE_BROTLI ON CACHE BOOL "" FORCE)
te4_declare_dep(freetype https://github.com/freetype/freetype.git VER-2-13-3)
FetchContent_MakeAvailable(freetype)
if(NOT TARGET Freetype::Freetype)
    add_library(Freetype::Freetype ALIAS freetype)
endif()
set(FREETYPE_FOUND TRUE CACHE BOOL "" FORCE)
set(FREETYPE_LIBRARY freetype CACHE STRING "" FORCE)
set(FREETYPE_LIBRARIES freetype png_static zlib CACHE STRING "" FORCE)
set(FREETYPE_INCLUDE_DIRS "${freetype_SOURCE_DIR}/include" CACHE PATH "" FORCE)

# ----------------------------------------------------------------------------
# 5. SDL2 + SDL2_image + SDL2_ttf (all static)
# ----------------------------------------------------------------------------
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST OFF CACHE BOOL "" FORCE)
set(SDL2_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
te4_declare_dep(SDL2 https://github.com/libsdl-org/SDL.git release-2.30.10)
FetchContent_MakeAvailable(SDL2)

set(SDL2IMAGE_INSTALL OFF CACHE BOOL "" FORCE)
set(SDL2IMAGE_SAMPLES OFF CACHE BOOL "" FORCE)
set(SDL2IMAGE_TESTS OFF CACHE BOOL "" FORCE)
set(SDL2IMAGE_VENDORED OFF CACHE BOOL "" FORCE)
set(SDL2IMAGE_DEPS_SHARED OFF CACHE BOOL "" FORCE)
set(SDL2IMAGE_PNG ON CACHE BOOL "" FORCE)
set(SDL2IMAGE_BACKEND_STB OFF CACHE BOOL "" FORCE)
set(SDL2IMAGE_JPG OFF CACHE BOOL "" FORCE)
set(SDL2IMAGE_BMP ON CACHE BOOL "" FORCE)
set(SDL2IMAGE_GIF ON CACHE BOOL "" FORCE)
set(SDL2IMAGE_TIF OFF CACHE BOOL "" FORCE)
set(SDL2IMAGE_WEBP OFF CACHE BOOL "" FORCE)
set(SDL2IMAGE_AVIF OFF CACHE BOOL "" FORCE)
set(SDL2IMAGE_JXL OFF CACHE BOOL "" FORCE)
set(SDL2IMAGE_LBM OFF CACHE BOOL "" FORCE)
set(SDL2IMAGE_PCX OFF CACHE BOOL "" FORCE)
set(SDL2IMAGE_PNM OFF CACHE BOOL "" FORCE)
set(SDL2IMAGE_QOI OFF CACHE BOOL "" FORCE)
set(SDL2IMAGE_SVG OFF CACHE BOOL "" FORCE)
set(SDL2IMAGE_TGA ON CACHE BOOL "" FORCE)
set(SDL2IMAGE_XCF OFF CACHE BOOL "" FORCE)
set(SDL2IMAGE_XPM OFF CACHE BOOL "" FORCE)
set(SDL2IMAGE_XV OFF CACHE BOOL "" FORCE)
te4_declare_dep(SDL2_image https://github.com/libsdl-org/SDL_image.git release-2.8.4)
FetchContent_MakeAvailable(SDL2_image)

set(SDL2TTF_INSTALL OFF CACHE BOOL "" FORCE)
set(SDL2TTF_SAMPLES OFF CACHE BOOL "" FORCE)
set(SDL2TTF_VENDORED OFF CACHE BOOL "" FORCE)
set(SDL2TTF_HARFBUZZ OFF CACHE BOOL "" FORCE)
te4_declare_dep(SDL2_ttf https://github.com/libsdl-org/SDL_ttf.git release-2.22.0)
FetchContent_MakeAvailable(SDL2_ttf)

# ----------------------------------------------------------------------------
# 6. OpenAL-Soft (static WASAPI by default; fallback to game-shipped DLL import lib)
# ----------------------------------------------------------------------------
if(TE4_STATIC_OPENAL)
    set(LIBTYPE STATIC CACHE STRING "" FORCE)
    set(ALSOFT_UTILS OFF CACHE BOOL "" FORCE)
    set(ALSOFT_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(ALSOFT_TESTS OFF CACHE BOOL "" FORCE)
    set(ALSOFT_INSTALL OFF CACHE BOOL "" FORCE)
    set(ALSOFT_UPDATE_BUILD_VERSION OFF CACHE BOOL "" FORCE)
    set(ALSOFT_EAX OFF CACHE BOOL "" FORCE)
    set(ALSOFT_EMBED_HRTF_DATA OFF CACHE BOOL "" FORCE)
    set(ALSOFT_BACKEND_WASAPI ON CACHE BOOL "" FORCE)
    set(ALSOFT_REQUIRE_WASAPI ON CACHE BOOL "" FORCE)
    set(ALSOFT_BACKEND_DSOUND OFF CACHE BOOL "" FORCE)
    set(ALSOFT_BACKEND_WINMM OFF CACHE BOOL "" FORCE)
    te4_declare_dep(openal-soft https://github.com/kcat/openal-soft.git 1.23.1)
    FetchContent_MakeAvailable(openal-soft)
    set(OPENAL_INCLUDE_DIR "${openal-soft_SOURCE_DIR}/include")
else()
    te4_declare_dep(openal-soft https://github.com/kcat/openal-soft.git 1.23.1)
    FetchContent_Populate(openal-soft)
    set(OPENAL_INCLUDE_DIR "${openal-soft_SOURCE_DIR}/include")

    if(WIN32 AND MINGW)
        find_program(DLLTOOL_EXECUTABLE NAMES dlltool i686-w64-mingw32-dlltool)
        set(OPENAL_IMPORT_LIB "${CMAKE_BINARY_DIR}/libOpenAL32.a")
        if(CMAKE_SIZEOF_VOID_P EQUAL 4)
            set(DLLTOOL_ARGS -m i386 -f --32)
        else()
            set(DLLTOOL_ARGS -m i386:x86-64)
        endif()
        add_custom_command(
            OUTPUT "${OPENAL_IMPORT_LIB}"
            COMMAND "${DLLTOOL_EXECUTABLE}" ${DLLTOOL_ARGS} -d "${CMAKE_SOURCE_DIR}/cmake/defs/OpenAL32.def" -l "${OPENAL_IMPORT_LIB}"
            DEPENDS "${CMAKE_SOURCE_DIR}/cmake/defs/OpenAL32.def"
            COMMENT "Generating OpenAL32 import library"
        )
        add_custom_target(openal_import_lib DEPENDS "${OPENAL_IMPORT_LIB}")
    endif()
endif()

# ----------------------------------------------------------------------------
# 6b. Vulkan-Headers (headers-only, dynamic loader) + static glslang (14.3.0)
# ----------------------------------------------------------------------------
if(TE4_ENABLE_VULKAN)
    te4_declare_dep(vulkan_headers https://github.com/KhronosGroup/Vulkan-Headers.git v1.3.296)
    FetchContent_Populate(vulkan_headers)
    set(VULKAN_HEADERS_INCLUDE_DIR "${vulkan_headers_SOURCE_DIR}/include")

    set(BUILD_EXTERNAL OFF CACHE BOOL "" FORCE)
    set(ENABLE_OPT OFF CACHE BOOL "" FORCE)
    set(ENABLE_HLSL OFF CACHE BOOL "" FORCE)
    set(ENABLE_GLSLANG_BINARIES OFF CACHE BOOL "" FORCE)
    set(GLSLANG_TESTS OFF CACHE BOOL "" FORCE)
    set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    set(ENABLE_SPVREMAPPER OFF CACHE BOOL "" FORCE)
    set(ALLOW_EXTERNAL_SPIRV_TOOLS OFF CACHE BOOL "" FORCE)
    set(ENABLE_PCH OFF CACHE BOOL "" FORCE)
    te4_declare_dep(glslang https://github.com/KhronosGroup/glslang.git 14.3.0)
    FetchContent_MakeAvailable(glslang)
endif()

# ----------------------------------------------------------------------------
# 7. LuaJIT 2.0 (v2.0.5+ HEAD — 100% bytecode-compatible with official 2.0.2 saves)
# ----------------------------------------------------------------------------
te4_declare_dep(luajit https://github.com/LuaJIT/LuaJIT.git v2.0)
FetchContent_Populate(luajit)
set(LUAJIT_SRC_DIR "${luajit_SOURCE_DIR}/src")
set(LUAJIT_LIB "${CMAKE_BINARY_DIR}/luajit-build/libluajit.a")

if(MINGW)
    find_program(MAKE_EXECUTABLE NAMES mingw32-make make)
    get_filename_component(MAKE_DIR "${MAKE_EXECUTABLE}" DIRECTORY)
    find_program(SH_EXECUTABLE NAMES sh HINTS "${MAKE_DIR}" "C:/msys64/usr/bin" "C:/Program Files/Git/usr/bin")
    get_filename_component(CC_DIR "${CMAKE_C_COMPILER}" DIRECTORY)
    get_filename_component(SH_DIR "${SH_EXECUTABLE}" DIRECTORY)
    string(REPLACE "\\" "/" _TE4_ENV_PATH "$ENV{PATH}")
    string(REGEX REPLACE "/+$" "" _TE4_ENV_PATH "${_TE4_ENV_PATH}")
    if(SH_EXECUTABLE AND NOT SH_EXECUTABLE MATCHES " ")
        set(LJ_SHELL_ARG SHELL="${SH_EXECUTABLE}")
    else()
        set(LJ_SHELL_ARG)
    endif()
    if(CMAKE_SIZEOF_VOID_P EQUAL 4)
        set(LJ_CC "${CMAKE_C_COMPILER} -m32")
    else()
        set(LJ_CC "${CMAKE_C_COMPILER}")
    endif()
    add_custom_command(
        OUTPUT "${LUAJIT_LIB}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/luajit-build"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${luajit_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/luajit-build/src-tree"
        COMMAND ${CMAKE_COMMAND} -DLUAJIT_SRC_DIR="${CMAKE_BINARY_DIR}/luajit-build/src-tree/src" -P "${CMAKE_SOURCE_DIR}/cmake/patch_luajit.cmake"
        COMMAND ${CMAKE_COMMAND} -E env "PATH=${CC_DIR};${SH_DIR};${_TE4_ENV_PATH}" -- "${MAKE_EXECUTABLE}" -j4 -C "${CMAKE_BINARY_DIR}/luajit-build/src-tree/src" ${LJ_SHELL_ARG} BUILDMODE=static TARGET_SYS=Windows HOST_CC="${LJ_CC}" CC="${LJ_CC}" XCFLAGS="-DLUAJIT_ENABLE_LUA52COMPAT=0 -I${CMAKE_SOURCE_DIR}/src/physfs" libluajit.a
        COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_BINARY_DIR}/luajit-build/src-tree/src/libluajit.a" "${LUAJIT_LIB}"
        DEPENDS "${CMAKE_SOURCE_DIR}/cmake/patch_luajit.cmake"
        COMMENT "Patching and building LuaJIT 2.0 static library (PhysFS-enabled)"
    )
    add_custom_target(luajit20_build DEPENDS "${LUAJIT_LIB}")
endif()

# ----------------------------------------------------------------------------
# 8. Embedded T-Engine4 sub-libraries
# ----------------------------------------------------------------------------
set(TE4_COMMON_INCLUDES
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/src/minizip"
    "${CMAKE_SOURCE_DIR}/src/luasocket"
    "${CMAKE_SOURCE_DIR}/src/fov"
    "${CMAKE_SOURCE_DIR}/src/expat"
    "${CMAKE_SOURCE_DIR}/src/lxp"
    "${CMAKE_SOURCE_DIR}/src/libtcod_import"
    "${CMAKE_SOURCE_DIR}/src/physfs"
    "${CMAKE_SOURCE_DIR}/src/bzip2"
    "${CMAKE_SOURCE_DIR}/src/web-cef3"
    "${LUAJIT_SRC_DIR}"
    "${zlib-ng_BINARY_DIR}"
    "${libpng_SOURCE_DIR}"
    "${libpng_BINARY_DIR}"
    "${OPENAL_INCLUDE_DIR}"
    "${SDL2_SOURCE_DIR}/include"
    "${SDL2_BINARY_DIR}/include"
    "${SDL2_BINARY_DIR}/include-config-$<LOWER_CASE:$<CONFIG>>"
    "${SDL2_image_SOURCE_DIR}/include"
    "${SDL2_ttf_SOURCE_DIR}"
    "${vorbis_SOURCE_DIR}/include"
    "${ogg_SOURCE_DIR}/include"
    "${ogg_BINARY_DIR}/include"
)
if(TE4_ENABLE_VULKAN)
    list(APPEND TE4_COMMON_INCLUDES "${VULKAN_HEADERS_INCLUDE_DIR}" "${glslang_SOURCE_DIR}")
endif()

# PhysFS + minizip (using SIMD zlib-ng!)
set(PHYSFS_SOURCES
    src/physfs/physfs.c
    src/physfs/physfs_byteorder.c
    src/physfs/physfs_unicode.c
    src/physfs/physfsrwops.c
    src/physfs/archivers/bind_physfs.c
    src/physfs/archivers/dir.c
    src/physfs/archivers/subzip.c
    src/physfs/archivers/zip.c
    src/minizip/ioapi.c
    src/minizip/mzip.c
)
if(WIN32)
    list(APPEND PHYSFS_SOURCES src/physfs/platform/windows.c)
else()
    list(APPEND PHYSFS_SOURCES src/physfs/platform/unix.c src/physfs/platform/posix.c)
endif()

add_library(te4_physfs STATIC ${PHYSFS_SOURCES})
target_compile_definitions(te4_physfs PRIVATE PHYSFS_SUPPORTS_ZIP)
target_include_directories(te4_physfs PRIVATE ${TE4_COMMON_INCLUDES})
target_link_libraries(te4_physfs PUBLIC zlib)

# LuaSocket
set(LUASOCKET_SOURCES
    src/luasocket/auxiliar.c
    src/luasocket/buffer.c
    src/luasocket/except.c
    src/luasocket/inet.c
    src/luasocket/io.c
    src/luasocket/luasocket.c
    src/luasocket/options.c
    src/luasocket/select.c
    src/luasocket/tcp.c
    src/luasocket/timeout.c
    src/luasocket/udp.c
    src/luasocket/mime.c
)
if(WIN32)
    list(APPEND LUASOCKET_SOURCES src/luasocket/wsocket.c)
else()
    list(APPEND LUASOCKET_SOURCES src/luasocket/usocket.c)
endif()
add_library(te4_luasocket STATIC ${LUASOCKET_SOURCES})
target_include_directories(te4_luasocket PRIVATE ${TE4_COMMON_INCLUDES})

file(GLOB FOV_SOURCES src/fov/*.c)
add_library(te4_fov STATIC ${FOV_SOURCES})
target_include_directories(te4_fov PRIVATE ${TE4_COMMON_INCLUDES})

file(GLOB LPEG_SOURCES src/lpeg/*.c)
add_library(te4_lpeg STATIC ${LPEG_SOURCES})
target_include_directories(te4_lpeg PRIVATE ${TE4_COMMON_INCLUDES})

file(GLOB LUAPROF_SOURCES src/luaprofiler/*.c)
add_library(te4_luaprofiler STATIC ${LUAPROF_SOURCES})
target_include_directories(te4_luaprofiler PRIVATE ${TE4_COMMON_INCLUDES})

file(GLOB TCOD_SOURCES src/libtcod_import/*.c)
add_library(te4_tcodimport STATIC ${TCOD_SOURCES})
target_include_directories(te4_tcodimport PRIVATE ${TE4_COMMON_INCLUDES})

file(GLOB EXPAT_SOURCES src/expat/*.c)
add_library(te4_expat STATIC ${EXPAT_SOURCES})
target_compile_definitions(te4_expat PRIVATE HAVE_MEMMOVE)
target_include_directories(te4_expat PRIVATE ${TE4_COMMON_INCLUDES})

file(GLOB LXP_SOURCES src/lxp/*.c)
add_library(te4_lxp STATIC ${LXP_SOURCES})
target_include_directories(te4_lxp PRIVATE ${TE4_COMMON_INCLUDES})

file(GLOB LUAMD5_SOURCES src/luamd5/*.c)
add_library(te4_luamd5 STATIC ${LUAMD5_SOURCES})
target_include_directories(te4_luamd5 PRIVATE ${TE4_COMMON_INCLUDES})

file(GLOB LZLIB_SOURCES src/lzlib/*.c)
add_library(te4_lzlib STATIC ${LZLIB_SOURCES})
target_include_directories(te4_lzlib PRIVATE ${TE4_COMMON_INCLUDES})
target_link_libraries(te4_lzlib PUBLIC zlib)

file(GLOB LUABITOP_SOURCES src/luabitop/*.c)
add_library(te4_luabitop STATIC ${LUABITOP_SOURCES})
target_include_directories(te4_luabitop PRIVATE ${TE4_COMMON_INCLUDES})

file(GLOB BZIP2_SOURCES src/bzip2/*.c)
add_library(te4_bzip2 STATIC ${BZIP2_SOURCES})
target_include_directories(te4_bzip2 PRIVATE ${TE4_COMMON_INCLUDES})

file(GLOB WFC_SOURCES src/wfc/*.cpp)
add_library(te4_wfc STATIC ${WFC_SOURCES})
target_include_directories(te4_wfc PRIVATE ${TE4_COMMON_INCLUDES})

add_library(te4_utf8proc STATIC src/utf8proc/utf8proc.c)
target_include_directories(te4_utf8proc PRIVATE ${TE4_COMMON_INCLUDES})

# ----------------------------------------------------------------------------
# 9. Main executable: t-engine
# ----------------------------------------------------------------------------
file(GLOB TE4_CORE_SOURCES src/*.c)
list(APPEND TE4_CORE_SOURCES
    src/rhi/rhi_matrix.c
    src/rhi/rhi_batch.c
    src/rhi/rhi_dispatch.c
    src/rhi/rhi_gl.c
    src/rhi/rhi_vk.c
    src/rhi/glsl_transpile.cpp
)
if(WIN32)
    list(APPEND TE4_CORE_SOURCES src/windows/icon.rc)
endif()

add_executable(t-engine WIN32 ${TE4_CORE_SOURCES})
add_dependencies(t-engine luajit20_build)
if(WIN32 AND MINGW AND NOT TE4_STATIC_OPENAL)
    add_dependencies(t-engine openal_import_lib)
endif()

target_include_directories(t-engine PRIVATE ${TE4_COMMON_INCLUDES})
target_compile_definitions(t-engine PRIVATE
    GLEW_STATIC
    TE4CORE_VERSION=17
    $<$<COMPILE_LANGUAGE:C>:_DEFAULT_VIDEOMODE_FLAGS_=SDL_HWSURFACE|SDL_DOUBLEBUF>
    $<$<BOOL:${WIN32}>:SELFEXE_WINDOWS>
    $<$<BOOL:${WIN32}>:TENGINE_HOME_PATH="T-Engine">
    $<$<BOOL:${TE4_ENABLE_DISCORD}>:DISCORD_TE4>
    $<$<BOOL:${TE4_ENABLE_STEAM_BRIDGE}>:STEAM_TE4>
    $<$<BOOL:${TE4_STATIC_OPENAL}>:AL_LIBTYPE_STATIC>
    $<$<BOOL:${TE4_ENABLE_VULKAN}>:TE4_ENABLE_VULKAN>
    $<$<BOOL:${TE4_ENABLE_VULKAN}>:VK_NO_PROTOTYPES>
)

if(MINGW)
    target_compile_options(t-engine PRIVATE -O3)
    target_link_options(t-engine PRIVATE
        -mwindows
        -Wl,--large-address-aware
        -static-libgcc
        -static-libstdc++
    )
endif()

target_link_libraries(t-engine PRIVATE
    te4_fov
    te4_luasocket
    te4_luaprofiler
    te4_lpeg
    te4_tcodimport
    te4_lxp
    te4_expat
    te4_luamd5
    te4_lzlib
    te4_luabitop
    te4_bzip2
    te4_wfc
    te4_utf8proc
    "${LUAJIT_LIB}"
    te4_physfs
    SDL2::SDL2main
    SDL2::SDL2-static
    SDL2_image::SDL2_image-static
    SDL2_ttf::SDL2_ttf-static
    vorbisfile
    vorbis
    ogg
    png_static
    freetype
    zlib
)

if(TE4_STATIC_OPENAL)
    target_link_libraries(t-engine PRIVATE OpenAL)
    if(WIN32 AND MINGW)
        target_link_libraries(t-engine PRIVATE ole32 winmm avrt ksuser uuid)
    endif()
elseif(WIN32 AND MINGW)
    target_link_libraries(t-engine PRIVATE "${OPENAL_IMPORT_LIB}")
endif()

if(TE4_ENABLE_VULKAN)
    target_link_libraries(t-engine PRIVATE glslang glslang-default-resource-limits SPIRV)

    add_executable(te4_shader_test
        tools/te4_shader_test.cpp
        src/rhi/glsl_transpile.cpp
    )
    target_include_directories(te4_shader_test PRIVATE "${glslang_SOURCE_DIR}" "${CMAKE_SOURCE_DIR}/src")
    target_link_libraries(te4_shader_test PRIVATE glslang glslang-default-resource-limits SPIRV)
    if(MINGW)
        target_link_options(te4_shader_test PRIVATE -static-libgcc -static-libstdc++)
    endif()
endif()

if(WIN32 AND MINGW)
    target_link_libraries(t-engine PRIVATE
        opengl32
        wsock32
        ws2_32
        winmm
        imm32
        version
        ole32
        oleaut32
        setupapi
        gdi32
        user32
        shell32
        advapi32
    )
endif()
