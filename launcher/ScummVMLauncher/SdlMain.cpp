// SdlMain.cpp — SDL_WinRTRunApp GL frontend for Xbox UWP
// Compiled WITHOUT /ZW (no C++/CX). Pure Win32 + SDL2 + Mesa WGL.
// Called from main.cpp via SDL_WinRTRunApp(sdl_main, NULL).

#include <windows.h>
#include <xaudio2.h>
#include <appmodel.h>
#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <vector>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

#include "SDL2/SDL.h"

#include "libretro.h"
#include "LogHelper.h"
#include "Presenter.h"

static Presenter g_presenter;

// ─── XAudio2 ring buffer ────────────────────────────────────────────────
static const int XA2_RING_FRAMES = 8192;
static const int XA2_MAX_SUBMIT = 2048;
static const int XA2_SUBMIT_BUFS = 8;

struct Xa2Voice : IXAudio2VoiceCallback
{
    IXAudio2SourceVoice* voice = nullptr;
    CRITICAL_SECTION cs{};
    std::vector<int16_t> ring;
    size_t writePos = 0;
    size_t count = 0;
    size_t capacity = 0;

    // Submit buffer pool: XAudio2 does NOT copy pAudioData on submit — the
    // memory must stay valid until OnBufferEnd. One shared buffer gets
    // clobbered by the next Pull while the voice is still playing it
    // (audible distortion). Each submit gets its own slot, freed only by
    // OnBufferEnd once the voice has retired that buffer.
    std::vector<int16_t> submitBufs[XA2_SUBMIT_BUFS];
    std::atomic<bool> slotInUse[XA2_SUBMIT_BUFS]{};

    void Init(IXAudio2* xa2, int rate)
    {
        InitializeCriticalSection(&cs);
        capacity = XA2_RING_FRAMES * 2;
        ring.resize(capacity);
        for (int i = 0; i < XA2_SUBMIT_BUFS; i++)
            submitBufs[i].resize(XA2_MAX_SUBMIT * 2);

        WAVEFORMATEX fx = {};
        fx.wFormatTag = WAVE_FORMAT_PCM;
        fx.nChannels = 2;
        fx.nSamplesPerSec = rate;
        fx.wBitsPerSample = 16;
        fx.nBlockAlign = 4;
        fx.nAvgBytesPerSec = rate * 4;

        xa2->CreateSourceVoice(&voice, &fx, 0, 1.0f, this);
        voice->Start(0);
        spdlog::info("[sdl] XAudio2 voice started ({}Hz)", rate);
    }

    void Push(const int16_t* data, size_t frames)
    {
        size_t samples = frames * 2;
        EnterCriticalSection(&cs);
        if (count + samples > capacity) { LeaveCriticalSection(&cs); return; }
        for (size_t i = 0; i < samples; i++)
            ring[(writePos + i) % capacity] = data[i];
        writePos = (writePos + samples) % capacity;
        count += samples;
        LeaveCriticalSection(&cs);
    }

    size_t Pull(int16_t* dst, size_t maxFrames)
    {
        EnterCriticalSection(&cs);
        size_t availFrames = count / 2;
        size_t frames = (availFrames < maxFrames) ? availFrames : maxFrames;
        size_t samples = frames * 2;
        size_t tail = (writePos + capacity - count) % capacity;
        for (size_t i = 0; i < samples; i++)
            dst[i] = ring[(tail + i) % capacity];
        count -= samples;
        LeaveCriticalSection(&cs);
        return frames;
    }

    // IXAudio2VoiceCallback — signatures from xaudio2.h
    STDMETHOD_(void, OnVoiceProcessingStart)(void*) {}
    STDMETHOD_(void, OnVoiceProcessingPassStart)(UINT32) {}
    STDMETHOD_(void, OnVoiceProcessingPassEnd)() {}
    STDMETHOD_(void, OnStreamEnd)() {}
    STDMETHOD_(void, OnBufferStart)(void*) {}
    STDMETHOD_(void, OnBufferEnd)(void* pContext) {
        if (pContext) {
            intptr_t slot = (intptr_t)pContext;
            if (slot >= 0 && slot < XA2_SUBMIT_BUFS)
                slotInUse[slot].store(false);
        }
    }
    STDMETHOD_(void, OnLoopEnd)(void*) {}
    STDMETHOD_(void, OnVoiceError)(void*, HRESULT) {}
};

static IXAudio2* g_xa2 = nullptr;
static IXAudio2MasteringVoice* g_masterVoice = nullptr;
static Xa2Voice g_xa2Voice;
static int g_audioRate = 48000;
static std::atomic<bool> g_audioThreadRunning{ false };

// High-resolution monotonic timer (nanoseconds since boot) for frame pacing.
static uint64_t QpcNs()
{
    LARGE_INTEGER freq, c;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    // Whole seconds apart: counter * 1e9 overflows after seconds on the console's fast counter.
    return (uint64_t)(c.QuadPart / freq.QuadPart * 1000000000 + c.QuadPart % freq.QuadPart * 1000000000 / freq.QuadPart);
}

// ─── Data paths (resolved via Win32 — no /ZW, no WinRT) ──────────────────
static std::string g_systemDir;
static std::string g_saveDir;
static std::string g_libretroDir;

// ─── Core option values (stored from SET_CORE_OPTIONS, returned via GET_VARIABLE) ──
static std::map<std::string, std::string> g_coreOptions;

// The core documents 2.0 as the cursor speed for 640x480 games.
static const std::map<std::string, const char*> kGameOptions = {
    {"scummvm_mapper_a", "RETROKE_LEFT_BUTTON"},
    {"scummvm_mapper_b", "RETROK_ESCAPE"},
    {"scummvm_mapper_x", "---"},
    {"scummvm_mapper_y", "---"},
    {"scummvm_mapper_l", "---"},
    {"scummvm_mapper_r", "---"},
    {"scummvm_mapper_l2", "---"},
    {"scummvm_mapper_r2", "RETROKE_FINE_CONTROL"},
    {"scummvm_mapper_l3", "---"},
    {"scummvm_mapper_r3", "---"},
    {"scummvm_mapper_select", "---"},
    {"scummvm_mapper_start", "---"},
    {"scummvm_gamepad_cursor_speed", "2.0"},
    {"scummvm_analog_response", "quadratic"},
};

static std::wstring Wide(const std::string& text)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), (int)text.size(), nullptr, 0);
    std::wstring wide(n, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, text.c_str(), (int)text.size(), &wide[0], n);
    return wide;
}

static bool FileExists(const std::string& path)
{
    return GetFileAttributesW(Wide(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

static std::string LocalStateDir()
{
    return g_saveDir.substr(0, g_saveDir.find_last_of('\\'));
}

// The game is part of the package; a copy in LocalState is for development.
static std::string FindGameHook()
{
    for (const std::string& dir : { g_libretroDir + "\\game\\max3", LocalStateDir() + "\\max3" }) {
        std::string hook = dir + "\\max3.scummvm";
        if (FileExists(hook)) return hook;
    }
    return {};
}

// ─── Remake layer switches: LocalState\remake.ini, everything is on by default ──
static struct { bool smooth = true, frame = true, hotspots = true, autosave = true; } g_remake;

static void ReadRemakeSettings()
{
    std::ifstream file(Wide(LocalStateDir() + "\\remake.ini"));
    for (std::string line; std::getline(file, line);) {
        auto equals = line.find('=');
        if (equals == std::string::npos) continue;
        std::string key = line.substr(0, equals);
        key.erase(key.find_last_not_of(" \t") + 1);
        bool on = std::atoi(line.c_str() + equals + 1) != 0;
        if (key == "smooth") g_remake.smooth = on;
        else if (key == "frame") g_remake.frame = on;
        else if (key == "hotspots") g_remake.hotspots = on;
        else if (key == "autosave") g_remake.autosave = on;
    }
    spdlog::info("[remake] smooth={} frame={} hotspots={} autosave={}",
        g_remake.smooth, g_remake.frame, g_remake.hotspots, g_remake.autosave);
}

// The core reads its two switches from scummvm.ini.
static void WriteCoreSettings()
{
    const std::wstring path = Wide(g_systemDir + "\\scummvm.ini");
    std::ostringstream out;
    bool written = false;
    {
        std::ifstream in(path);
        for (std::string line; std::getline(in, line);) {
            if (line.rfind("max3_", 0) == 0 || line.rfind("enable_unsupported_game_warning", 0) == 0) continue;
            out << line << '\n';
            if (!written && line.rfind("[scummvm]", 0) == 0) {
                out << "enable_unsupported_game_warning=false\n"
                    << "max3_autosave=" << (g_remake.autosave ? "true" : "false") << '\n'
                    << "max3_hotspots=" << (g_remake.hotspots ? "true" : "false") << '\n';
                written = true;
            }
        }
    }
    if (!written) { spdlog::error("[remake] no [scummvm] section in scummvm.ini"); return; }
    std::ofstream(path, std::ios::trunc) << out.str();
}

static bool ShowArt(const char* name)
{
    SDL_Surface* file = SDL_LoadBMP((g_libretroDir + "\\Assets\\" + name).c_str());
    SDL_Surface* image = file ? SDL_ConvertSurfaceFormat(file, SDL_PIXELFORMAT_BGR24, 0) : nullptr;
    if (image) {
        std::vector<unsigned char> rows((size_t)image->w * image->h * 3);
        for (int y = 0; y < image->h; y++)
            memcpy(&rows[(size_t)y * image->w * 3], (char*)image->pixels + (size_t)y * image->pitch, (size_t)image->w * 3);
        g_presenter.SetArt(rows.data(), image->w, image->h);
    } else {
        g_presenter.SetArt(nullptr, 0, 0);
        spdlog::warn("[remake] {}: {}", name, SDL_GetError());
    }
    SDL_FreeSurface(image);
    SDL_FreeSurface(file);
    return g_presenter.HasArt();
}

// ─── Core function pointers ─────────────────────────────────────────────
static struct {
    HMODULE dll = nullptr;

    void (__cdecl* init)(void) = nullptr;
    void (__cdecl* deinit)(void) = nullptr;
    void (__cdecl* run)(void) = nullptr;
    bool (__cdecl* load)(const retro_game_info*) = nullptr;
    void (__cdecl* unload)(void) = nullptr;

    void (__cdecl* set_environment)(retro_environment_t) = nullptr;
    void (__cdecl* set_video_refresh)(retro_video_refresh_t) = nullptr;
    void (__cdecl* set_audio_batch)(retro_audio_sample_batch_t) = nullptr;
    void (__cdecl* set_input_poll)(retro_input_poll_t) = nullptr;
    void (__cdecl* set_input_state)(retro_input_state_t) = nullptr;

    unsigned (__cdecl* api_version)(void) = nullptr;
    void (__cdecl* get_system_info)(retro_system_info*) = nullptr;

    std::atomic<bool> loaded{ false };
    std::atomic<bool> running{ false };
    std::atomic<bool> shutdownRequested{ false };
    retro_pixel_format pixelFormat = RETRO_PIXEL_FORMAT_RGB565;

    SDL_Window* window = nullptr;
    SDL_GLContext glContext = nullptr;
    std::atomic<bool> hwRenderAccepted{ false };
    retro_hw_context_reset_t contextReset = nullptr;

    // GL FBO for HW rendering — core renders into this, we blit to screen
    unsigned int fbo = 0;
    int coreWidth = 0;
    int coreHeight = 0;

    // Cached GL function pointers for blit (resolved once at init)
    void (*glBindFramebuffer)(unsigned int, unsigned int) = nullptr;
    void (*glBlitFramebuffer)(int, int, int, int, int, int, int, int, unsigned int, unsigned int) = nullptr;
    void (*glViewport)(int, int, int, int) = nullptr;
    void (*glClear)(unsigned int) = nullptr;
    void (*glClearColor)(float, float, float, float) = nullptr;
    void (*glGetIntegerv)(unsigned int, int*) = nullptr;
    void (*glGetTexParameteriv)(unsigned int, unsigned int, int*) = nullptr;

    // Core filter state detected via GL probe at video_cb time.
    // 0 = unknown / unprobed, 1 = linear (filter ON), 2 = nearest (filter OFF).
    std::atomic<int> coreFilterLinear{ 0 };

    // Core-reported geometry (from SET_SYSTEM_AV_INFO / SET_GEOMETRY)
    unsigned int geomBaseW = 0;
    unsigned int geomBaseH = 0;
    float geomAspect = 0.0f;
    double avFps = 60.0;             // timing.fps from SET_SYSTEM_AV_INFO

    std::atomic<bool> joypadState[16]{};
    std::atomic<int16_t> analogState[4]{};
} g_core;

// Forward decl for get_proc_address (needs to be free function, not lambda)
static retro_proc_address_t sdl_get_proc_address(const char* name);
static uintptr_t sdl_get_framebuffer(void);

#define LOAD_SYM(name, target) do { \
    g_core.target = decltype(g_core.target)(GetProcAddress(g_core.dll, "retro_" #name)); \
    if (!g_core.target) spdlog::warn("[sdl] retro_" #name " not found"); \
} while(0)

static bool LoadCoreDll()
{
    wchar_t buf[MAX_PATH] = { 0 };
    DWORD n = GetModuleFileNameW(NULL, buf, MAX_PATH);
    std::wstring exeDir;
    if (n > 0) {
        std::wstring p(buf, n);
        auto pos = p.find_last_of(L'\\');
        exeDir = (pos != std::wstring::npos) ? p.substr(0, pos) : L".";
    } else {
        exeDir = L".";
    }
    std::wstring corePath = exeDir + L"\\cores\\scummvm_libretro.dll";

    spdlog::info("[sdl] loading core: {}", corePath);
    g_core.dll = LoadLibraryW(corePath.c_str());
    if (!g_core.dll) {
        spdlog::error("[sdl] LoadLibrary FAILED gle={:08X}", GetLastError());
        return false;
    }

    LOAD_SYM(init, init);
    LOAD_SYM(deinit, deinit);
    LOAD_SYM(run, run);
    LOAD_SYM(load_game, load);
    LOAD_SYM(unload_game, unload);
    LOAD_SYM(set_environment, set_environment);
    LOAD_SYM(set_video_refresh, set_video_refresh);
    LOAD_SYM(set_audio_sample_batch, set_audio_batch);
    LOAD_SYM(set_input_poll, set_input_poll);
    LOAD_SYM(set_input_state, set_input_state);
    LOAD_SYM(api_version, api_version);
    LOAD_SYM(get_system_info, get_system_info);

    if (!g_core.init || !g_core.run || !g_core.load || !g_core.set_environment) {
        spdlog::error("[sdl] core missing critical exports");
        return false;
    }
    spdlog::info("[sdl] core loaded OK (api={})", g_core.api_version ? g_core.api_version() : -1);
    return true;
}
#undef LOAD_SYM

// ─── Retro GL callbacks (free functions for C function pointer compat) ───
static retro_proc_address_t sdl_get_proc_address(const char* name)
{
    auto p = (retro_proc_address_t)SDL_GL_GetProcAddress(name);
    static int s_procCount = 0;
    if (++s_procCount <= 10 || s_procCount % 50 == 0)
        spdlog::info("[sdl] get_proc_address #{}: {} = {}", s_procCount, name, (void*)p);
    return p;
}

static uintptr_t sdl_get_framebuffer(void)
{
    static int s_fbCount = 0;
    if (++s_fbCount <= 5)
        spdlog::info("[sdl] get_framebuffer #{} → FBO={}", s_fbCount, g_core.fbo);
    return (uintptr_t)g_core.fbo;
}

// ─── Env handler ────────────────────────────────────────────────────────
static bool retro_env(unsigned cmd, void* data)
{
    switch (cmd)
    {
    case RETRO_ENVIRONMENT_SET_ROTATION:
        return false;
    case RETRO_ENVIRONMENT_GET_OVERSCAN:
        return false;
    case RETRO_ENVIRONMENT_GET_CAN_DUPE:
        *(bool*)data = true;
        return true;
    case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
        g_core.pixelFormat = *(retro_pixel_format*)data;
        spdlog::info("[sdl] SET_PIXEL_FORMAT={}", (int)g_core.pixelFormat);
        return true;
    case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
        return false;
    case RETRO_ENVIRONMENT_SET_KEYBOARD_CALLBACK:
        return false;
    case RETRO_ENVIRONMENT_SET_GEOMETRY:
    {
        auto geom = (retro_game_geometry*)data;
        if (geom) {
            g_core.geomBaseW = geom->base_width;
            g_core.geomBaseH = geom->base_height;
            g_core.geomAspect = geom->aspect_ratio > 0.f
                ? geom->aspect_ratio
                : (float)geom->base_width / (float)geom->base_height;
            spdlog::info("[sdl] SET_GEOMETRY: base={}x{} aspect={:.4f}",
                geom->base_width, geom->base_height, g_core.geomAspect);
        }
        return true;
    }
    case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
    {
        auto cb = (retro_log_callback*)data;
        cb->log = [](enum retro_log_level level, const char* fmt, ...) {
            char buf[1024];
            va_list args;
            va_start(args, fmt);
            vsnprintf(buf, sizeof(buf), fmt, args);
            va_end(args);
            switch (level) {
            case RETRO_LOG_ERROR: spdlog::error("[core] {}", buf); break;
            case RETRO_LOG_WARN:  spdlog::warn("[core] {}", buf); break;
            default:             spdlog::info("[core] {}", buf); break;
            }
        };
        return true;
    }
    case RETRO_ENVIRONMENT_SET_FRAME_TIME_CALLBACK:
        return true;
    case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:
    {
        auto av = (retro_system_av_info*)data;
        if (av) {
            g_core.geomBaseW = av->geometry.base_width;
            g_core.geomBaseH = av->geometry.base_height;
            g_core.geomAspect = av->geometry.aspect_ratio > 0.f
                ? av->geometry.aspect_ratio
                : (float)av->geometry.base_width / (float)av->geometry.base_height;
            if (av->timing.fps > 1.f)
                g_core.avFps = av->timing.fps;
            if (av->timing.sample_rate > 0)
                g_audioRate = (int)av->timing.sample_rate;
            spdlog::info("[sdl] SET_SYSTEM_AV_INFO: base={}x{} aspect={:.4f} fps={:.2f} rate={:.0f}",
                av->geometry.base_width, av->geometry.base_height, g_core.geomAspect,
                av->timing.fps, av->timing.sample_rate);
        }
        return true;
    }
    case RETRO_ENVIRONMENT_SET_PROC_ADDRESS_CALLBACK:
        return true;
    case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
        return true;
    case RETRO_ENVIRONMENT_GET_VARIABLE:
    {
        auto var = (retro_variable*)data;
        if (!var || !var->key) return false;
        std::string key = var->key;
        if (g_remake.hotspots && (key == "scummvm_mapper_l" || key == "scummvm_mapper_r")) {
            var->value = key.back() == 'l' ? "RETROK_F11" : "RETROK_F12";
            return true;
        }
        auto forced = kGameOptions.find(key);
        if (forced != kGameOptions.end()) {
            var->value = forced->second;
            return true;
        }
        // Check stored core options first
        auto it = g_coreOptions.find(key);
        if (it != g_coreOptions.end()) {
            var->value = it->second.c_str();
            if (g_coreOptions.size() <= 30) // log first boot's options
                spdlog::info("[sdl] GET_VARIABLE {} = {} (stored)", key, var->value);
            return true;
        }
        if (key == "scummvm_video_hw_acceleration") {
            var->value = "enabled";
            spdlog::info("[sdl] GET_VARIABLE {} = enabled (GL)", key);
            return true;
        }
        if (key == "scummvm_gui_aspect_ratio") {
            var->value = "1";
            return true;
        }
        spdlog::warn("[sdl] GET_VARIABLE {} = NULL (unknown)", key);
        var->value = nullptr;
        return true;
    }
    case RETRO_ENVIRONMENT_SET_VARIABLES:
    {
        auto vars = (retro_core_option_definition*)data;
        if (vars) for (int i = 0; vars[i].key; i++) {
            if (vars[i].default_value)
                g_coreOptions[vars[i].key] = vars[i].default_value;
            spdlog::info("[sdl] SET_VARIABLES: {} = {}", vars[i].key,
                vars[i].default_value ? vars[i].default_value : "?");
        }
        return true;
    }
    case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
        if (data) *(unsigned*)data = 2;
        return true;
    case RETRO_ENVIRONMENT_SET_CORE_OPTIONS:
    {
        auto opts = (retro_core_option_definition*)data;
        if (opts) for (int i = 0; opts[i].key; i++) {
            if (opts[i].default_value)
                g_coreOptions[opts[i].key] = opts[i].default_value;
        }
        spdlog::info("[sdl] SET_CORE_OPTIONS stored {} options", g_coreOptions.size());
        return true;
    }
    case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2:
    {
        auto v2 = (retro_core_options_v2*)data;
        if (v2 && v2->definitions) {
            for (int i = 0; v2->definitions[i].key; i++) {
                if (v2->definitions[i].default_value)
                    g_coreOptions[v2->definitions[i].key] = v2->definitions[i].default_value;
            }
        }
        spdlog::info("[sdl] SET_CORE_OPTIONS_V2 stored {} options", g_coreOptions.size());
        return true;
    }
    case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2_INTL:
    {
        auto intl = (retro_core_options_v2_intl*)data;
        if (intl && intl->us) {
            auto defs = intl->us->definitions;
            if (defs) for (int i = 0; defs[i].key; i++) {
                if (defs[i].default_value)
                    g_coreOptions[defs[i].key] = defs[i].default_value;
            }
        }
        spdlog::info("[sdl] SET_CORE_OPTIONS_V2_INTL stored {} options", g_coreOptions.size());
        return true;
    }
    case RETRO_ENVIRONMENT_GET_LANGUAGE:
        if (data) *(unsigned*)data = RETRO_LANGUAGE_ENGLISH;
        return true;
    case RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS:
        return true;
    case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS:
        return false;
    case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
        if (data) *(const char**)data = g_systemDir.c_str();
        return true;
    case RETRO_ENVIRONMENT_GET_TARGET_REFRESH_RATE:
        if (data) *(float*)data = (float)g_core.avFps;
        return true;
    case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
        if (data) *(const char**)data = g_saveDir.c_str();
        return true;
    case RETRO_ENVIRONMENT_GET_LIBRETRO_PATH:
        if (data) *(const char**)data = g_libretroDir.c_str();
        return true;
    case RETRO_ENVIRONMENT_SET_HW_RENDER:
    {
        auto hw = (retro_hw_render_callback*)data;
        spdlog::info("[sdl] SET_HW_RENDER requested (ctx={})", (int)hw->context_type);
        if (hw->context_type == RETRO_HW_CONTEXT_OPENGL ||
            hw->context_type == RETRO_HW_CONTEXT_OPENGL_CORE)
        {
            hw->context_type = RETRO_HW_CONTEXT_OPENGL;
            hw->get_current_framebuffer = sdl_get_framebuffer;
            hw->get_proc_address = sdl_get_proc_address;
            g_core.contextReset = hw->context_reset;
            spdlog::info("[sdl] SET_HW_RENDER: context_reset={} get_proc={} get_fb={}",
                (void*)hw->context_reset, (void*)sdl_get_proc_address, (void*)sdl_get_framebuffer);
            if (g_core.window && g_core.glContext)
                SDL_GL_MakeCurrent(g_core.window, g_core.glContext);
            g_core.hwRenderAccepted = true;
            spdlog::info("[sdl] SET_HW_RENDER=ACCEPTED (OpenGL via SDL2/Mesa)");
            // Call context_reset immediately — GL context is already created and current.
            // The core needs this to initialize its GL resources (shaders, textures, FBOs).
            if (g_core.contextReset) {
                spdlog::info("[sdl] calling context_reset() NOW (in handler)");
                g_core.contextReset();
                spdlog::info("[sdl] context_reset() done");
            } else {
                spdlog::warn("[sdl] context_reset is NULL — core GL resources NOT initialized");
            }
            return true;
        }
        spdlog::warn("[sdl] SET_HW_RENDER REJECTED (ctx={})", (int)hw->context_type);
        return false;
    }
    case RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE:
        if (data) *(int*)data = 3; // audio + video both enabled
        return true;
    case RETRO_ENVIRONMENT_SHUTDOWN:
        spdlog::info("[sdl] core requested SHUTDOWN");
        g_core.shutdownRequested = true;
        return true;
    default:
        return false;
    }
}

// ─── Video callback ─────────────────────────────────────────────────────
static int s_frameCount = 0;
static void retro_video_cb(const void* data, unsigned w, unsigned h, size_t pitch)
{
    if (++s_frameCount <= 5 || s_frameCount % 300 == 0) {
        spdlog::info("[sdl] retro_video_cb #{}: data={} w={} h={} pitch={} hw={}",
            s_frameCount, (uintptr_t)data, w, h, pitch, g_core.hwRenderAccepted.load());
    }
    if (data == RETRO_HW_FRAME_BUFFER_VALID && g_core.hwRenderAccepted.load()) {
        // Core rendered into FBO — blit to default framebuffer (screen) at window size
        if (g_core.fbo && g_core.window) {
            if (g_core.glBindFramebuffer && g_core.glBlitFramebuffer && g_core.glViewport) {
                int winW = 0, winH = 0;
                SDL_GL_GetDrawableSize(g_core.window, &winW, &winH);

                // Reset cached GL state that the core may depend on next frame:
                // clear to black, restore default framebuffer binding.
                if (g_core.glClear) {
                    g_core.glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
                    g_core.glBindFramebuffer(0x8CA9, 0); // GL_DRAW_FRAMEBUFFER = screen
                    g_core.glClear(0x00004000);
                }

                // Probe the core's filter state: the core applies its own
                // nearest/linear sampling when drawing into the FBO, and the
                // last-bound 2D texture's MAG_FILTER reflects _currentState.
                // Probe at video_cb time so the final blit keeps the core's
                // result crisp (filter OFF → blit NEAREST) or smooth (filter
                // ON → blit LINEAR) instead of re-smoothing unconditionally.
                unsigned blitFilter = 0x2601; // GL_LINEAR default
                if (g_core.glGetIntegerv && g_core.glGetTexParameteriv) {
                    int tex = 0, mag = 0;
                    g_core.glGetIntegerv(0x8069, &tex); // GL_TEXTURE_BINDING_2D
                    if (tex != 0) {
                        g_core.glGetTexParameteriv(0x0DE1, 0x2800, &mag); // GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER
                        if (mag == 0x2600) { // GL_NEAREST
                            blitFilter = 0x2600;
                            if (g_core.coreFilterLinear.load() != 2) {
                                g_core.coreFilterLinear.store(2);
                                spdlog::info("[sdl] core filter = NEAREST (tex={})", tex);
                            }
                        } else if (g_core.coreFilterLinear.load() != 1) {
                            g_core.coreFilterLinear.store(1);
                            spdlog::info("[sdl] core filter = LINEAR (tex={} mag=0x{:X})", tex, mag);
                        }
                    } else if (g_core.coreFilterLinear.load() == 0) {
                        spdlog::info("[sdl] filter probe: no 2D texture bound (fallback LINEAR)");
                    }
                }

                // Compute aspect-corrected destination rect (letterbox/pillarbox, centered).
                float aspect = g_core.geomAspect > 0.f
                    ? g_core.geomAspect
                    : (w > 0 && h > 0) ? (float)w / (float)h : 16.f / 9.f;
                int dstW = winW, dstH = (int)((float)winW / aspect);
                if (dstH > winH) { dstH = winH; dstW = (int)((float)winH * aspect); }
                int dstX = (winW - dstW) / 2;
                int dstY = (winH - dstH) / 2;

                if (s_frameCount <= 5) {
                    spdlog::info("[sdl] blit FBO {} → screen {}x{} (src {}x{}) dst {}x{} at {}x{} aspect={:.4f}",
                        g_core.fbo, winW, winH, w, h, dstW, dstH, dstX, dstY, aspect);
                }

                if (g_presenter.HasArt()) g_presenter.DrawArt(winW, winH);
                if (!g_presenter.DrawFrame((int)w, (int)h, dstX, dstY, dstW, dstH)) {
                    g_core.glViewport(0, 0, winW, winH);
                    g_core.glBindFramebuffer(0x8CA8, g_core.fbo);  // GL_READ_FRAMEBUFFER
                    g_core.glBindFramebuffer(0x8CA9, 0);            // GL_DRAW_FRAMEBUFFER = screen
                    g_core.glBlitFramebuffer(0, 0, (int)w, (int)h, dstX, dstY, dstX + dstW, dstY + dstH, 0x00004000, blitFilter);
                }
                g_core.glBindFramebuffer(0x8CA9, 0);
            }
        }
        SDL_GL_SwapWindow(g_core.window);
        return;
    }
    // SW frame — log first few
    if (s_frameCount <= 5) {
        spdlog::info("[sdl] SW frame #{}: w={} h={} pitch={}", s_frameCount, w, h, pitch);
    }
}

// ─── Audio callback ─────────────────────────────────────────────────────
static size_t retro_audio_batch_cb(const int16_t* data, size_t frames)
{
    if (g_xa2Voice.voice) g_xa2Voice.Push(data, frames);
    return frames;
}

// ─── Input ──────────────────────────────────────────────────────────────
static void retro_input_poll_cb() {
}

static int16_t retro_input_state_cb(unsigned port, unsigned device, unsigned index, unsigned id)
{
    if (port != 0) return 0;

    if (device == RETRO_DEVICE_ANALOG) {
        if (index < 2 && id < 2)
            return g_core.analogState[index * 2 + id].load();
        return 0;
    }
    if (device == RETRO_DEVICE_JOYPAD) {
        if (id < 16)
            return g_core.joypadState[id].load() ? 1 : 0;
        return 0;
    }
    return 0;
}

// ─── Audio pull thread ──────────────────────────────────────────────────
static void AudioPullThread()
{
    spdlog::info("[sdl] audio pull thread started");

    while (g_audioThreadRunning.load())
    {
        if (!g_xa2Voice.voice) { Sleep(10); continue; }

        XAUDIO2_VOICE_STATE state;
        g_xa2Voice.voice->GetState(&state);
        if (state.BuffersQueued >= 3) { Sleep(1); continue; }

        // Grab a free submit slot. The voice plays from the slot's memory
        // until OnBufferEnd frees it — never reuse one that is in flight.
        int slot = -1;
        for (int i = 0; i < XA2_SUBMIT_BUFS; i++) {
            if (!g_xa2Voice.slotInUse[i].load()) { slot = i; break; }
        }
        if (slot < 0) { Sleep(1); continue; }

        size_t frames = g_xa2Voice.Pull(g_xa2Voice.submitBufs[slot].data(), XA2_MAX_SUBMIT);
        if (frames == 0) { Sleep(1); continue; }

        g_xa2Voice.slotInUse[slot].store(true);
        XAUDIO2_BUFFER xbuf = {};
        xbuf.AudioBytes = (UINT32)(frames * 4);
        xbuf.pAudioData = (BYTE*)g_xa2Voice.submitBufs[slot].data();
        xbuf.pContext = (void*)(intptr_t)slot;
        g_xa2Voice.voice->SubmitSourceBuffer(&xbuf, nullptr);
    }
    spdlog::info("[sdl] audio pull thread stopped");
}

// ─── SDL main (called by SDL_WinRTRunApp after CoreWindow creation) ─────
// Bridges: defined in main.cpp (compiled with /ZW)
extern "C" bool Bootstrap_Run();
extern "C" void WinRT_ActivateWindow();
extern "C" void WinRT_LogMemory(const char* tag);

// Non-GL boot work: data staging (zip extraction on every new version), data
// paths and the ~125 MB core DLL load. Runs on a worker thread so the UI
// thread can activate the window and keep presenting frames — without a
// debugger the Xbox PLM kills an app that stalls the UI thread at launch
// (DISCOVERIES §17/§18). GL work stays on the UI thread (context is current there).
static bool BootWorker()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    BootTrace(L"worker: begin");

    // Run Bootstrap (stages scummvm.zip, writes scummvm.ini, sets DataPaths).
    bool bootstrapped = Bootstrap_Run();
    spdlog::info("[sdl] Bootstrap::Run() = {}", bootstrapped);

    // Resolve LocalState from the log path already set by main.cpp
    // (main.cpp uses ApplicationData::Current->LocalFolder which is correct on Xbox).
    {
        std::wstring logPath = spdlog::g_logPath;
        std::wstring localState;
        if (!logPath.empty()) {
            // logPath = <LocalState>\scummvm-debug.log → strip filename
            auto pos = logPath.find_last_of(L'\\');
            if (pos != std::wstring::npos)
                localState = logPath.substr(0, pos);
        }
        if (localState.empty()) {
            // Fallback: LOCALAPPDATA on Xbox already points inside package\AC
            // LocalState is a sibling: go up from \AC to package root, then \LocalState
            wchar_t la[MAX_PATH] = { 0 };
            DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH - 1);
            if (n > 0 && n < MAX_PATH) {
                std::wstring s(la);
                auto ac = s.find(L"\\AC");
                if (ac != std::wstring::npos && ac + 3 == s.size())
                    localState = s.substr(0, ac) + L"\\LocalState";
                else
                    localState = s + L"\\LocalState";
            }
        }
        if (!localState.empty()) {
            g_systemDir = spdlog::detail::utf8_from_wide((localState + L"\\system").c_str());
            g_saveDir = spdlog::detail::utf8_from_wide((localState + L"\\saves").c_str());
        }
        // libretro path = exe directory
        wchar_t buf[MAX_PATH] = { 0 };
        DWORD m = GetModuleFileNameW(NULL, buf, MAX_PATH);
        if (m > 0) {
            std::wstring p(buf, m);
            auto pos = p.find_last_of(L'\\');
            std::wstring dir = (pos != std::wstring::npos) ? p.substr(0, pos) : L".";
            g_libretroDir = spdlog::detail::utf8_from_wide(dir.c_str());
        }
    }

    // Create dirs if needed
    {
        std::wstring ws(g_systemDir.begin(), g_systemDir.end());
        CreateDirectoryW(ws.c_str(), NULL);
        ws = std::wstring(g_saveDir.begin(), g_saveDir.end());
        CreateDirectoryW(ws.c_str(), NULL);
    }

    spdlog::info("[sdl] SYSTEM_DIR={}", g_systemDir);
    spdlog::info("[sdl] SAVE_DIR={}", g_saveDir);
    spdlog::info("[sdl] LIBRETRO_DIR={}", g_libretroDir);
    BootTrace(L"worker: bootstrap + paths done");

    bool ok = LoadCoreDll();
    BootTrace(ok ? L"worker: core DLL loaded" : L"worker: core DLL FAILED");
    CoUninitialize();
    return ok;
}

// Clear the default framebuffer to black and present — keeps the compositor
// fed while the boot worker runs.
static void PresentBlank()
{
    if (g_core.glClear && g_core.glClearColor && g_core.glBindFramebuffer) {
        g_core.glBindFramebuffer(0x8CA9, 0); // GL_DRAW_FRAMEBUFFER = screen
        g_core.glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        g_core.glClear(0x00004000);          // GL_COLOR_BUFFER_BIT
    }
    SDL_GL_SwapWindow(g_core.window);
}

static SDL_GameController* FirstPad()
{
    for (int i = 0; i < SDL_NumJoysticks(); i++)
        if (SDL_IsGameController(i))
            if (SDL_GameController* pad = SDL_GameControllerOpen(i)) return pad;
    return nullptr;
}

// Shows a full-screen picture until one of the buttons is pressed and released. A button that was
// already down does not count. Returns INVALID when the app has to close or the picture is missing.
static SDL_GameControllerButton AskWithArt(const char* art, SDL_GameController*& pad,
                                           std::initializer_list<SDL_GameControllerButton> buttons)
{
    static const std::pair<SDL_Scancode, SDL_GameControllerButton> keys[] = {
        { SDL_SCANCODE_RETURN, SDL_CONTROLLER_BUTTON_A }, { SDL_SCANCODE_ESCAPE, SDL_CONTROLLER_BUTTON_B },
        { SDL_SCANCODE_X, SDL_CONTROLLER_BUTTON_X },      { SDL_SCANCODE_Y, SDL_CONTROLLER_BUTTON_Y },
        { SDL_SCANCODE_M, SDL_CONTROLLER_BUTTON_START },
    };
    if (!ShowArt(art)) return SDL_CONTROLLER_BUTTON_INVALID;
    spdlog::info("[remake] showing {}", art);
    bool down[SDL_CONTROLLER_BUTTON_MAX] = {};
    bool focused = true;
    for (;;) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            int button = SDL_CONTROLLER_BUTTON_INVALID;
            bool released = false;
            switch (ev.type) {
            case SDL_QUIT:
                SDL_PushEvent(&ev);
                return SDL_CONTROLLER_BUTTON_INVALID;
            case SDL_CONTROLLERDEVICEADDED:
                if (!pad) pad = SDL_GameControllerOpen(ev.cdevice.which);
                break;
            case SDL_CONTROLLERDEVICEREMOVED:
                if (pad && ev.cdevice.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad))) {
                    SDL_GameControllerClose(pad);
                    pad = FirstPad();
                }
                break;
            case SDL_WINDOWEVENT:
                if (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST) focused = false;
                if (ev.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) focused = true;
                break;
            case SDL_CONTROLLERBUTTONDOWN:
            case SDL_CONTROLLERBUTTONUP:
                button = ev.cbutton.button;
                released = ev.type == SDL_CONTROLLERBUTTONUP;
                break;
            case SDL_KEYDOWN:
            case SDL_KEYUP:
                for (auto& key : keys)
                    if (ev.key.repeat == 0 && ev.key.keysym.scancode == key.first) button = key.second;
                released = ev.type == SDL_KEYUP;
                break;
            }
            for (SDL_GameControllerButton wanted : buttons) {
                if (button != wanted || !focused) continue;
                if (released && down[wanted]) return wanted;
                down[wanted] = !released;
            }
        }
        if (!focused) {
            Sleep(16);
            continue;
        }
        int winW = 0, winH = 0;
        SDL_GL_GetDrawableSize(g_core.window, &winW, &winH);
        g_presenter.DrawArt(winW, winH);
        SDL_GL_SwapWindow(g_core.window);
    }
}

static void ShowHelp(SDL_GameController*& pad)
{
    AskWithArt("help-1080.bmp", pad, { SDL_CONTROLLER_BUTTON_A, SDL_CONTROLLER_BUTTON_B, SDL_CONTROLLER_BUTTON_START });
}

static void ShowSideArt()
{
    if (g_remake.frame) ShowArt("frame-1080.bmp");
    else g_presenter.SetArt(nullptr, 0, 0);
}

extern "C" int sdl_main(int argc, char* argv[])
{
    spdlog::info("[sdl] sdl_main entered — " FRONTEND_VERSION);
    BootTrace(L"sdl_main entered");

    // Activate the window immediately (SDL would only do it on the first
    // event pump, after the whole boot).
    WinRT_ActivateWindow();

    auto bootFuture = std::async(std::launch::async, BootWorker);
    BootTrace(L"boot worker launched");

    // SDL Init
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) < 0) {
        spdlog::error("[sdl] SDL_Init FAILED: {}", SDL_GetError());
        return 1;
    }
    spdlog::info("[sdl] SDL2 initialized OK");

    // GL attributes
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 6);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_COMPATIBILITY);
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);

    // Window (FULLSCREEN_DESKTOP = auto-stretch)
    g_core.window = SDL_CreateWindow(
        "ScummVM",
        SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
        0, 0,
        SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_ALLOW_HIGHDPI
    );
    if (!g_core.window) {
        spdlog::error("[sdl] SDL_CreateWindow FAILED: {}", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    spdlog::info("[sdl] SDL_CreateWindow OK (FULLSCREEN_DESKTOP)");

    // GL Context
    g_core.glContext = SDL_GL_CreateContext(g_core.window);
    if (!g_core.glContext) {
        spdlog::warn("[sdl] GL 4.6 compat FAILED: {}", SDL_GetError());
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_COMPATIBILITY);
        g_core.glContext = SDL_GL_CreateContext(g_core.window);
    }
    if (!g_core.glContext) {
        spdlog::error("[sdl] SDL_GL_CreateContext FAILED: {}", SDL_GetError());
        SDL_DestroyWindow(g_core.window);
        SDL_Quit();
        return 1;
    }
    SDL_GL_MakeCurrent(g_core.window, g_core.glContext);
    {
        typedef const unsigned char* (__stdcall* FN_glGetString)(unsigned);
        auto _glGetString = (FN_glGetString)SDL_GL_GetProcAddress("glGetString");
        spdlog::info("[sdl] GL context active — vendor={} renderer={}",
            _glGetString ? (const char*)_glGetString(0x1F00) : "?",
            _glGetString ? (const char*)_glGetString(0x1F01) : "?");
    }
    BootTrace(L"GL context created");
    WinRT_LogMemory("after GL context");

    // Enable vsync to pace the render loop
    SDL_GL_SetSwapInterval(1);

    // Cache GL function pointers for blit (resolved once, not per-frame)
    g_core.glBindFramebuffer = (decltype(g_core.glBindFramebuffer))SDL_GL_GetProcAddress("glBindFramebuffer");
    g_core.glBlitFramebuffer = (decltype(g_core.glBlitFramebuffer))SDL_GL_GetProcAddress("glBlitFramebuffer");
    g_core.glViewport = (decltype(g_core.glViewport))SDL_GL_GetProcAddress("glViewport");
    g_core.glClear = (decltype(g_core.glClear))SDL_GL_GetProcAddress("glClear");
    g_core.glClearColor = (decltype(g_core.glClearColor))SDL_GL_GetProcAddress("glClearColor");
    g_core.glGetIntegerv = (decltype(g_core.glGetIntegerv))SDL_GL_GetProcAddress("glGetIntegerv");
    g_core.glGetTexParameteriv = (decltype(g_core.glGetTexParameteriv))SDL_GL_GetProcAddress("glGetTexParameteriv");
    spdlog::info("[sdl] GL procs cached: bindFB={} blitFB={} viewport={} clear={} getInt={} getTexParam={}",
        (void*)g_core.glBindFramebuffer, (void*)g_core.glBlitFramebuffer, (void*)g_core.glViewport, (void*)g_core.glClear,
        (void*)g_core.glGetIntegerv, (void*)g_core.glGetTexParameteriv);

    // Create FBO for HW render — core renders into this, we blit to screen at window size
    {
        int winW = 0, winH = 0;
        SDL_GL_GetDrawableSize(g_core.window, &winW, &winH);
        // The window can report a smaller size at first, and the ScummVM menu needs up to 1920x1080.
        if (!g_presenter.Init(SDL_GL_GetProcAddress, winW > 1920 ? winW : 1920, winH > 1080 ? winH : 1080))
            spdlog::error("[remake] presenter: {}", g_presenter.error);
        g_core.fbo = g_presenter.fbo;
        spdlog::info("[sdl] FBO created: id={} size={}x{}", g_core.fbo, winW, winH);
    }

    // XAudio2 — XAudio2Create already initializes; no separate Initialize() call.
    // Note: COM Release() not available without /ZW — cleanup handled at process exit.
    {
        HRESULT hr = XAudio2Create(&g_xa2, 0, XAUDIO2_DEFAULT_PROCESSOR);
        if (SUCCEEDED(hr)) hr = g_xa2->CreateMasteringVoice(&g_masterVoice);
        if (SUCCEEDED(hr)) {
            g_xa2Voice.Init(g_xa2, g_audioRate);
            spdlog::info("[sdl] XAudio2 OK");
        } else {
            spdlog::warn("[sdl] no sound, XAudio2 FAILED: 0x{:08X}", (unsigned)hr);
        }
    }

    // Pump events + present black frames until the boot worker finishes
    // (staging + core DLL load). Events stay queued for the main loop; only
    // SDL_QUIT is checked here.
    BootTrace(L"GL ready — waiting for boot worker");
    int waitFrames = 0;
    do {
        SDL_PumpEvents();
        if (SDL_HasEvent(SDL_QUIT)) {
            spdlog::info("[sdl] quit requested during boot");
            bootFuture.wait();
            SDL_Quit();
            return 0;
        }
        PresentBlank();
        if (++waitFrames == 1)
            BootTrace(L"first frame presented");
    } while (bootFuture.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready);
    spdlog::info("[sdl] boot worker done after {} wait frames", waitFrames);
    WinRT_LogMemory("after core DLL load");

    if (!bootFuture.get()) {
        spdlog::error("[sdl] core load FAILED");
        SDL_Quit(); // handles GL context + window teardown internally
        return 1;
    }

    SDL_GameController* pad = FirstPad();
    if (pad) spdlog::info("[sdl] gamepad: {}", SDL_GameControllerName(pad));

    ReadRemakeSettings();
    WriteCoreSettings();
    g_presenter.smooth = g_remake.smooth;
    spdlog::info("[remake] shader: {}", !g_remake.smooth ? "off" : g_presenter.CanSmooth() ? "undither + bicubic" : "failed, plain blit");

    const std::string save = g_saveDir + "\\max3remake.sav";
    const bool saved = g_remake.autosave && FileExists(save);
    bool newGame = !saved;
    while (saved && AskWithArt("start-1080.bmp", pad, { SDL_CONTROLLER_BUTTON_A, SDL_CONTROLLER_BUTTON_Y }) == SDL_CONTROLLER_BUTTON_Y) {
        newGame = AskWithArt("confirm-1080.bmp", pad, { SDL_CONTROLLER_BUTTON_X, SDL_CONTROLLER_BUTTON_B }) == SDL_CONTROLLER_BUTTON_X;
        if (newGame) break;
    }
    if (newGame) ShowHelp(pad);
    if (SDL_HasEvent(SDL_QUIT)) { SDL_Quit(); return 0; }
    spdlog::info("[remake] {}", newGame ? "new game" : "continue");
    if (saved && newGame) {
        MoveFileExW(Wide(save).c_str(), Wide(save + ".bak").c_str(), MOVEFILE_REPLACE_EXISTING);
        DeleteFileW(Wide(g_saveDir + "\\max3remake.old").c_str());
    }
    ShowSideArt();

    // Init core
    g_core.set_environment(retro_env);
    g_core.set_video_refresh(retro_video_cb);
    g_core.set_audio_batch(retro_audio_batch_cb);
    g_core.set_input_poll(retro_input_poll_cb);
    g_core.set_input_state(retro_input_state_cb);

    // context_reset is already called in the SET_HW_RENDER handler above
    // (GL context is current at that point).

    g_core.init();
    spdlog::info("[sdl] retro_init OK");
    BootTrace(L"retro_init done");
    SDL_PumpEvents();

    // Without the game the ScummVM menu opens.
    const std::string hook = FindGameHook();
    retro_game_info game{};
    game.path = hook.c_str();
    spdlog::info("[sdl] game hook: {}", hook.empty() ? "none, opening the ScummVM menu" : hook);
    if (!g_core.load(hook.empty() ? nullptr : &game)) {
        spdlog::error("[sdl] retro_load_game FAILED");
    } else {
        spdlog::info("[sdl] retro_load_game OK");
        g_core.loaded = true;
    }
    BootTrace(L"retro_load_game done");
    WinRT_LogMemory("after retro_load_game");
    g_core.running = true;

    // Audio pull thread
    g_audioThreadRunning = true;
    std::thread audioThread(AudioPullThread);
    audioThread.detach();

    spdlog::info("[sdl] entering main loop");
    BootTrace(L"entering main loop");

    // ─── Poll-based input (dosbox-uwp pattern) ──────────────────────
    // Snapshot joypad+analog state BEFORE each retro_run() call.
    // Clear all buttons, poll current physical state, feed to core.
    // This avoids stale state from missed SDL events.
    struct PadMap { SDL_GameControllerButton sdlBtn; unsigned retroId; };
    static const PadMap padMap[] = {
        { SDL_CONTROLLER_BUTTON_A,             RETRO_DEVICE_ID_JOYPAD_A },
        { SDL_CONTROLLER_BUTTON_B,             RETRO_DEVICE_ID_JOYPAD_B },
        { SDL_CONTROLLER_BUTTON_X,             RETRO_DEVICE_ID_JOYPAD_X },
        { SDL_CONTROLLER_BUTTON_Y,             RETRO_DEVICE_ID_JOYPAD_Y },
        { SDL_CONTROLLER_BUTTON_LEFTSHOULDER,  RETRO_DEVICE_ID_JOYPAD_L },
        { SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, RETRO_DEVICE_ID_JOYPAD_R },
        { SDL_CONTROLLER_BUTTON_BACK,          RETRO_DEVICE_ID_JOYPAD_SELECT },
        { SDL_CONTROLLER_BUTTON_LEFTSTICK,     RETRO_DEVICE_ID_JOYPAD_L3 },
        { SDL_CONTROLLER_BUTTON_RIGHTSTICK,    RETRO_DEVICE_ID_JOYPAD_R3 },
        { SDL_CONTROLLER_BUTTON_DPAD_UP,       RETRO_DEVICE_ID_JOYPAD_UP },
        { SDL_CONTROLLER_BUTTON_DPAD_DOWN,     RETRO_DEVICE_ID_JOYPAD_DOWN },
        { SDL_CONTROLLER_BUTTON_DPAD_LEFT,     RETRO_DEVICE_ID_JOYPAD_LEFT },
        { SDL_CONTROLLER_BUTTON_DPAD_RIGHT,    RETRO_DEVICE_ID_JOYPAD_RIGHT },
    };

    struct KeyMap { SDL_Scancode key; unsigned retroId; };
    static const KeyMap keyMap[] = {
        { SDL_SCANCODE_UP,     RETRO_DEVICE_ID_JOYPAD_UP },
        { SDL_SCANCODE_DOWN,   RETRO_DEVICE_ID_JOYPAD_DOWN },
        { SDL_SCANCODE_LEFT,   RETRO_DEVICE_ID_JOYPAD_LEFT },
        { SDL_SCANCODE_RIGHT,  RETRO_DEVICE_ID_JOYPAD_RIGHT },
        { SDL_SCANCODE_RETURN, RETRO_DEVICE_ID_JOYPAD_A },
        { SDL_SCANCODE_ESCAPE, RETRO_DEVICE_ID_JOYPAD_B },
        { SDL_SCANCODE_Q,      RETRO_DEVICE_ID_JOYPAD_L },
        { SDL_SCANCODE_E,      RETRO_DEVICE_ID_JOYPAD_R },
    };

    auto PollGamepad = [&]() {
        const Uint8* keyboard = SDL_GetKeyboardState(nullptr);
        for (int i = 0; i < 16; i++)
            g_core.joypadState[i].store(false);
        for (auto& m : keyMap)
            if (keyboard[m.key]) g_core.joypadState[m.retroId].store(true);
        if (!pad) return;

        // Poll digital buttons
        for (auto& m : padMap)
            if (SDL_GameControllerGetButton(pad, m.sdlBtn)) g_core.joypadState[m.retroId].store(true);

        // Poll triggers → L2/R2
        int16_t lt = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
        int16_t rt = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
        g_core.joypadState[RETRO_DEVICE_ID_JOYPAD_L2].store(lt > 8192);
        g_core.joypadState[RETRO_DEVICE_ID_JOYPAD_R2].store(rt > 8192);

        // Poll analog sticks — RAW values (no frontend deadzone).
        // The core applies its own deadzone via retro_setting_get_analog_deadzone().
        // This matches the old event-driven behavior that worked.
        //
        // Clamp to ±32767: the libretro spec range is [-32767, 32767]. Xbox
        // pads deliver raw -32768 at full up/left travel, which overflows the
        // core's int16 abs() in mapper_get_device_key_value() (abs(-32768)=32768
        // wraps back to -32768, so `res > 1` is false → mapper returns 0 → cursor
        // stops). RetroArch clamps the same way, which is why up/left work there.
        int16_t rawLX = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX);
        int16_t rawLY = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY);
        int16_t rawRX = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_RIGHTX);
        int16_t rawRY = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_RIGHTY);
        g_core.analogState[0].store(rawLX < -32767 ? -32767 : rawLX);
        g_core.analogState[1].store(rawLY < -32767 ? -32767 : rawLY);
        g_core.analogState[2].store(rawRX < -32767 ? -32767 : rawRX);
        g_core.analogState[3].store(rawRY < -32767 ? -32767 : rawRY);
    };

    auto SetPaused = [&](bool paused) {
        spdlog::info("[sdl] {}", paused ? "paused" : "resumed");
        for (int i = 0; i < 16; i++) g_core.joypadState[i].store(false);
        for (int i = 0; i < 4; i++) g_core.analogState[i].store(0);
        if (!g_xa2Voice.voice) return;
        if (paused) g_xa2Voice.voice->Stop(0);
        else g_xa2Voice.voice->Start(0);
    };

    // Main loop
    bool quit = false;
    bool paused = false;
    bool help = false;
    int runCount = 0;
    int evCount = 0;
    while (!quit)
    {
        // Drain SDL events — only for quit/device/disconnect
        SDL_Event ev;
        while (SDL_PollEvent(&ev))
        {
            evCount++;
            switch (ev.type)
            {
            case SDL_QUIT:
                quit = true;
                break;
            case SDL_JOYDEVICEADDED:
                spdlog::info("[sdl] joystick #{} added (name={})", ev.jdevice.which, SDL_JoystickNameForIndex(ev.jdevice.which));
                break;
            case SDL_JOYDEVICEREMOVED:
                spdlog::info("[sdl] joystick removed");
                break;
            case SDL_CONTROLLERDEVICEADDED:
                if (!pad) {
                    pad = SDL_GameControllerOpen(ev.cdevice.which);
                    if (pad) spdlog::info("[sdl] gamepad connected: {}", SDL_GameControllerName(pad));
                }
                break;
            case SDL_CONTROLLERDEVICEREMOVED:
                if (pad && ev.cdevice.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad))) {
                    spdlog::info("[sdl] gamepad disconnected");
                    SDL_GameControllerClose(pad);
                    for (int i = 0; i < 16; i++) g_core.joypadState[i].store(false);
                    for (int i = 0; i < 4; i++) g_core.analogState[i].store(0);
                    pad = FirstPad();
                }
                break;
            case SDL_CONTROLLERBUTTONUP:
                help = help || ev.cbutton.button == SDL_CONTROLLER_BUTTON_START;
                break;
            case SDL_KEYUP:
                help = help || ev.key.keysym.scancode == SDL_SCANCODE_M;
                break;
            case SDL_WINDOWEVENT:
                if (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST && !paused)
                    SetPaused(paused = true);
                else if (ev.window.event == SDL_WINDOWEVENT_FOCUS_GAINED && paused)
                    SetPaused(paused = false);
                break;
            }
        }

        if (quit) break;

        if (paused) {
            Sleep(16);
            continue;
        }

        if (help) {
            help = false;
            SetPaused(true);
            ShowHelp(pad);
            ShowSideArt();
            SetPaused(false);
            continue;
        }

        // Snapshot gamepad state BEFORE retro_run
        PollGamepad();

        // Log input stats every 300 frames
        if (++runCount <= 3 || runCount % 300 == 0) {
            spdlog::info("[sdl] retro_run #{} | ev={} dpad=[{}{}{}{}] btn=[ABXY:{}{}LR:{}{}]",
                runCount, evCount,
                g_core.joypadState[RETRO_DEVICE_ID_JOYPAD_UP].load() ? "U" : "-",
                g_core.joypadState[RETRO_DEVICE_ID_JOYPAD_DOWN].load() ? "D" : "-",
                g_core.joypadState[RETRO_DEVICE_ID_JOYPAD_LEFT].load() ? "L" : "-",
                g_core.joypadState[RETRO_DEVICE_ID_JOYPAD_RIGHT].load() ? "R" : "-",
                g_core.joypadState[RETRO_DEVICE_ID_JOYPAD_A].load() ? "A" : "-",
                g_core.joypadState[RETRO_DEVICE_ID_JOYPAD_B].load() ? "B" : "-",
                g_core.joypadState[RETRO_DEVICE_ID_JOYPAD_L].load() ? "L" : "-",
                g_core.joypadState[RETRO_DEVICE_ID_JOYPAD_R].load() ? "R" : "-");
            evCount = 0;
            WinRT_LogMemory("main loop");
        }

        if (g_core.loaded && g_core.running) {
            g_core.run();
        }

        if (g_core.shutdownRequested.load()) {
            spdlog::info("[sdl] core requested SHUTDOWN");
            quit = true;
        }

        // ─── Real-time frame pacing ──────────────────────────────────────
        // The core mixes exactly sample_rate/frame_rate samples per retro_run.
        // The loop MUST advance at that real-time cadence or audio production
        // drifts from the 48kHz voice drain (overrun = dropped frames =
        // crackle; underrun = gaps). The vsync swap only throttles when the
        // core produces a frame, so idle GUI looping ran free.
        static uint64_t s_nextFrameNs = 0;
        double frameNs = 1e9 / (g_core.avFps > 1.0 ? g_core.avFps : 60.0);
        uint64_t nowNs = QpcNs();
        if (s_nextFrameNs == 0) s_nextFrameNs = nowNs;
        s_nextFrameNs += (uint64_t)frameNs;
        if (s_nextFrameNs < nowNs) {
            // Fell behind (frame under budget is impossible to recover) —
            // resync to now rather than spiraling.
            s_nextFrameNs = nowNs + (uint64_t)frameNs;
        }
        uint64_t remain = s_nextFrameNs - nowNs;
        if (remain > 2000000ULL)  // coarse sleep, leave ~1ms for the spinner
            Sleep((DWORD)((remain - 1000000ULL) / 1000000ULL));
        while (QpcNs() < s_nextFrameNs) {}
    }

    // Cleanup
    spdlog::info("[sdl] shutting down...");
    g_audioThreadRunning = false;
    Sleep(100);

    if (g_core.loaded) {
        g_core.unload();
        g_core.deinit();
    }
    if (g_core.dll) FreeLibrary(g_core.dll);
    if (g_xa2Voice.voice) {
        g_xa2Voice.voice->Stop(0, 0);
        g_xa2Voice.voice->FlushSourceBuffers();
        // Release not available without /ZW; process exit handles cleanup
    }
    if (g_masterVoice) { /* ditto */ g_masterVoice = nullptr; }
    if (g_xa2) { /* ditto */ g_xa2 = nullptr; }
    if (g_core.glContext) SDL_GL_DeleteContext(g_core.glContext);
    if (g_core.window) SDL_DestroyWindow(g_core.window);
    SDL_Quit();
    spdlog::info("[sdl] cleanup done");
    return 0;
}
