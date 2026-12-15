// A small libretro frontend for melonDS 1.x, made for Recore (single player, single thread).
//
// It does what the Recore single-player core needs: the game from memory, BIOS and firmware from
// the system directory (FreeBIOS and direct boot otherwise), XRGB8888 screens in a few layouts,
// touch through the pointer, 32768 Hz audio, the in-game save as /saves/<rom>.sav, states, reset
// the Recore `mic` extension, the OpenGL renderer on WebGL2 (by option) and Nintendo WFC through
// the Rebit proxy (always on, wfc/net_wfc.cpp). No cheats or DSi yet.
#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

#include "libretro.h"
#include "rebit_mic.h"
#include "frontend_internal.h"

#include "Args.h"
#include "GPU.h"
#include "GPU_Soft.h"
#include "GPU_OpenGL.h"
#include "NDS.h"
#include "ARMJIT.h"
#include "NDSCart.h"
#include "Platform.h"
#include "SPI.h"
#include "SPI_Firmware.h"
#include "WifiAP.h"
#include "frontend/mic_blow.h"
#include "wfc/net_wfc.h"
#include "Savestate.h"
#include "version.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#else
#define EMSCRIPTEN_KEEPALIVE
#endif

namespace melonDS { extern u32 RebitJitNativeMask; extern s32 RebitMaxIterationCycles; extern u32 RebitJitColdRuns; } // diagnostics, ARMJIT_WASM
using namespace melonDS;

namespace
{
retro_environment_t environ_cb;
retro_video_refresh_t video_cb;
retro_audio_sample_batch_t audio_batch_cb;
retro_input_poll_t input_poll_cb;
retro_input_state_t input_state_cb;
retro_log_printf_t log_cb;

constexpr int ScreenW = 256;
constexpr int ScreenH = 192;

enum class Layout { TopBottom, BottomTop, LeftRight, RightLeft, TopOnly, BottomOnly, HybridTop, HybridBottom };

struct LayoutInfo
{
    int width, height;
    int topX, topY;       // -1: not shown
    int bottomX, bottomY; // -1: not shown
    int topScale = 1, bottomScale = 1;
};

// Hybrid layouts as the 0.9.3 core draws them (hybrid ratio 2, small screen "Bottom"): the main
// screen at 2x on the left and the other screen at 1x in the right column, 772x384 in all
constexpr int HybridW = ScreenW * 2 + ScreenW + 4;
constexpr int HybridH = ScreenH * 2;
constexpr int HybridSmallX = ScreenW * 2 + 2;

std::unique_ptr<NDS> nds;
void Log(retro_log_level level, const char* fmt, ...);
std::string romName;
std::string savePath;

Layout layout = Layout::TopBottom;
bool touchEnabled = true;
bool jitEnabled = true;

// Recore (native/src/recore_core.c): hands the loaded content's buffer to the core
extern "C" void* recore_core_take_content(uint32_t* size) __attribute__((weak));

// the OpenGL renderer on Recore's WebGL2 context (rebit_gl.h)
bool glWanted = false;      // melonds_opengl_renderer, read at load
bool glActive = false;      // the GLRenderer runs
bool glSplitWanted = false; // melonds_gl_targets=split: split targets even with OES_draw_buffers_indexed
bool glFailed = false;      // the GLRenderer raised a GL error in this game: software until the next load
u64 glFrames = 0;           // frames the GLRenderer drew since it started
retro_hw_render_callback hwRender {};
GLuint presentReadFB[2] = {0, 0};
GLuint presentReadTex = 0;
bool jitStats = false;
// what the last serialization saw (SaveToBuffer): stateEpoch moves whenever the emulator does
u64 stateEpoch = 1;
u64 stateBufferEpoch = 0;
u32 stateBufferLength = 0;
bool benchNullRenderer = false; // melonds_bench_null_renderer
// Automatic speed (melonds_sync_cycles=auto, the default): melonDS syncs the ARM9 and the ARM7 every 64
// system cycles, about 17,000 times a frame, which costs far more on WebAssembly than natively. While a
// device cannot run a frame within the frame's time (a slow phone), the sync is relaxed a step (128,
// 256, then 512 cycles: 5-10% less work a frame); when frames are fast again it steps back to exact.
bool syncAuto = true;
double syncFrameMs = 0;      // the frames' cost, smoothed
int syncSlowFrames = 0;      // frames in a row over the slow threshold
int syncFastFrames = 0;      // frames in a row under the fast threshold
int syncSettleFrames = 0;    // frames left before the cost counts (after a load: the JIT compiles)
bool jitBranchOptimizations = true;
bool jitLiteralOptimizations = true;
int jitMaxBlockSize = 32;
u64 framesRun = 0;
bool touching = false;
u32 frameBuffer[HybridW * HybridH];

// in-game save: melonDS hands over the whole save on every write; it reaches the file once the game
// has stopped writing for a while, as the 0.9.3 frontend did
std::vector<u8> pendingSave;
bool saveDirty = false;
u64 saveTouchedMs = 0;
constexpr u64 SaveFlushDelayMs = 2000;

RebitMicBuffer rebitMic;
bool micOpen = false;
double micPhase = 0;
bool blowHeld = false;
int micBlowPos = 0;


LayoutInfo CurrentLayout()
{
    switch (layout)
    {
    case Layout::BottomTop: return {ScreenW, ScreenH * 2, 0, ScreenH, 0, 0};
    case Layout::LeftRight: return {ScreenW * 2, ScreenH, 0, 0, ScreenW, 0};
    case Layout::RightLeft: return {ScreenW * 2, ScreenH, ScreenW, 0, 0, 0};
    case Layout::TopOnly: return {ScreenW, ScreenH, 0, 0, -1, -1};
    case Layout::BottomOnly: return {ScreenW, ScreenH, -1, -1, 0, 0};
    // big top screen, the touch screen small at the lower right
    case Layout::HybridTop: return {HybridW, HybridH, 0, 0, HybridSmallX, ScreenH, 2, 1};
    // big touch screen, the top screen small at the upper right
    case Layout::HybridBottom: return {HybridW, HybridH, HybridSmallX, 0, 0, 0, 1, 2};
    case Layout::TopBottom:
    default: return {ScreenW, ScreenH * 2, 0, 0, 0, ScreenH};
    }
}

const char* GetVariable(const char* key)
{
    retro_variable var = {key, nullptr};
    if (environ_cb && environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
        return var.value;
    return nullptr;
}

void ReadVariables()
{
    if (const char* value = GetVariable("melonds_screen_layout"))
    {
        if (!strcmp(value, "Bottom/Top")) layout = Layout::BottomTop;
        else if (!strcmp(value, "Left/Right")) layout = Layout::LeftRight;
        else if (!strcmp(value, "Right/Left")) layout = Layout::RightLeft;
        else if (!strcmp(value, "Top Only")) layout = Layout::TopOnly;
        else if (!strcmp(value, "Bottom Only")) layout = Layout::BottomOnly;
        else if (!strcmp(value, "Hybrid Top")) layout = Layout::HybridTop;
        else if (!strcmp(value, "Hybrid Bottom")) layout = Layout::HybridBottom;
        else layout = Layout::TopBottom;
    }
    if (const char* value = GetVariable("melonds_touch_mode"))
        touchEnabled = strcmp(value, "Disabled") != 0;
    if (const char* value = GetVariable("melonds_opengl_renderer"))
        glWanted = strcmp(value, "enabled") == 0;
    if (const char* value = GetVariable("melonds_gl_targets"))
        glSplitWanted = strcmp(value, "split") == 0;
    if (const char* value = GetVariable("melonds_jit"))
        jitEnabled = strcmp(value, "disabled") != 0;
    if (const char* value = GetVariable("melonds_jit_stats"))
        jitStats = strcmp(value, "enabled") == 0;
    if (const char* value = GetVariable("melonds_jit_branch"))
        jitBranchOptimizations = strcmp(value, "disabled") != 0;
    if (const char* value = GetVariable("melonds_jit_literal"))
        jitLiteralOptimizations = strcmp(value, "disabled") != 0;
    if (const char* value = GetVariable("melonds_jit_native"))
        melonDS::RebitJitNativeMask = strtoul(value, nullptr, 0);
    if (const char* value = GetVariable("melonds_jit_cold_runs"))
        melonDS::RebitJitColdRuns = atoi(value) > 0 ? atoi(value) : 4;
    if (const char* value = GetVariable("melonds_sync_cycles"))
    {
        syncAuto = strcmp(value, "auto") == 0;
        if (!syncAuto)
            melonDS::RebitMaxIterationCycles = atoi(value) >= 16 ? atoi(value) : 64;
    }
    if (const char* value = GetVariable("melonds_bench_null_renderer"))
        benchNullRenderer = strcmp(value, "enabled") == 0;
    if (const char* value = GetVariable("melonds_jit_block_size"))
        jitMaxBlockSize = atoi(value) > 0 ? atoi(value) : 32;
}

const char* SystemDirectory()
{
    const char* dir = nullptr;
    if (environ_cb && environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &dir) && dir)
        return dir;
    return ".";
}

const char* SaveDirectory()
{
    const char* dir = nullptr;
    if (environ_cb && environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &dir) && dir)
        return dir;
    return SystemDirectory();
}

bool ReadFile(const std::string& path, std::vector<u8>& out)
{
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (!file)
        return false;
    std::fseek(file, 0, SEEK_END);
    const long length = std::ftell(file);
    std::fseek(file, 0, SEEK_SET);
    out.resize(length > 0 ? length : 0);
    const bool ok = length <= 0 || std::fread(out.data(), 1, out.size(), file) == out.size();
    std::fclose(file);
    return ok;
}

void FlushSave(bool force)
{
    if (!saveDirty || savePath.empty())
        return;
    if (!force && Platform::GetMSCount() - saveTouchedMs < SaveFlushDelayMs)
        return;
    if (std::FILE* file = std::fopen(savePath.c_str(), "wb"))
    {
        std::fwrite(pendingSave.data(), 1, pendingSave.size(), file);
        std::fclose(file);
    }
    saveDirty = false;
}

void SetDateTimeFromHost()
{
    const std::time_t now = std::time(nullptr);
    std::tm local = *std::localtime(&now);
    nds->RTC.SetDateTime(local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec);
}

void BootCart()
{
    nds->Reset();
    if (nds->NeedsDirectBoot())
        nds->SetupDirectBoot(romName);
    SetDateTimeFromHost();
    nds->Start();
}

void UpdateInput()
{
    input_poll_cb();
    static const unsigned keys[12] = {
        RETRO_DEVICE_ID_JOYPAD_A, RETRO_DEVICE_ID_JOYPAD_B, RETRO_DEVICE_ID_JOYPAD_SELECT, RETRO_DEVICE_ID_JOYPAD_START,
        RETRO_DEVICE_ID_JOYPAD_RIGHT, RETRO_DEVICE_ID_JOYPAD_LEFT, RETRO_DEVICE_ID_JOYPAD_UP, RETRO_DEVICE_ID_JOYPAD_DOWN,
        RETRO_DEVICE_ID_JOYPAD_R, RETRO_DEVICE_ID_JOYPAD_L, RETRO_DEVICE_ID_JOYPAD_X, RETRO_DEVICE_ID_JOYPAD_Y,
    };
    const u32 bits = input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_MASK);
    u32 mask = 0xFFF;
    for (int i = 0; i < 12; i++)
        if (bits & (1u << keys[i]))
            mask &= ~(1u << i);
    nds->SetKeyMask(mask);

    const bool lidClosed = bits & (1u << RETRO_DEVICE_ID_JOYPAD_L3);
    if (lidClosed != nds->IsLidClosed())
        nds->SetLidClosed(lidClosed);

    const bool blowNow = (bits & (1u << RETRO_DEVICE_ID_JOYPAD_L2)) != 0;
    if (blowNow)
    {
        // Do not replay real mic audio captured while the blow key was held.
        rebitMic.clear();
        if (!blowHeld)
            nds->Mic.ClearInput();
    }
    else if (blowHeld)
    {
        // Clear buffered blow noise so the DS hears silence (or fresh mic PCM) right away.
        nds->Mic.ClearInput();
    }
    blowHeld = blowNow;

    bool touchNow = false;
    const LayoutInfo info = CurrentLayout();
    if (touchEnabled && info.bottomX >= 0 && input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED))
    {
        const int px = input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_X);
        const int py = input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_Y);
        const int x = ((px + 0x8000) * info.width / 0x10000 - info.bottomX) / info.bottomScale;
        const int y = ((py + 0x8000) * info.height / 0x10000 - info.bottomY) / info.bottomScale;
        if (x >= 0 && x < ScreenW && y >= 0 && y < ScreenH)
        {
            nds->TouchScreen(x, y);
            touchNow = true;
        }
    }
    if (!touchNow && touching)
        nds->ReleaseScreen();
    touching = touchNow;
}

// The GL renderer's two screens (layers of an array texture) into Recore's render target, by blits.
void PresentGL()
{
    void* top = nullptr;
    void* bottom = nullptr;
    nds->GPU.GetRenderer().GetFramebuffers(&top, &bottom);
    const GLuint texture = top ? *static_cast<GLuint*>(top) : 0;
    const LayoutInfo info = CurrentLayout();

    glDisable(GL_SCISSOR_TEST);

    if (!presentReadFB[0])
        glGenFramebuffers(2, presentReadFB);
    if (texture && texture != presentReadTex)
    {
        for (int layer = 0; layer < 2; layer++)
        {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, presentReadFB[layer]);
            glFramebufferTextureLayer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, texture, 0, layer);
            glReadBuffer(GL_COLOR_ATTACHMENT0);
        }
        presentReadTex = texture;
    }

    const GLuint target = (GLuint)hwRender.get_current_framebuffer();
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, target);
    if (layout == Layout::HybridTop || layout == Layout::HybridBottom)
    {
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
    }

    // the renderer's size: 256x192 per screen times its scale
    const int scale = 1;
    const int w = ScreenW * scale, h = ScreenH * scale;
    auto blit = [&](int layer, int x0, int y0, int screenScale) {
        if (x0 < 0 || !texture)
            return;
        glBindFramebuffer(GL_READ_FRAMEBUFFER, presentReadFB[layer]);
        const int dw = ScreenW * screenScale, dh = ScreenH * screenScale;
        // Recore's target has its origin at the bottom left; the layout's at the top left
        const int dy0 = info.height - y0 - dh;
        // the renderer's screens are stored top row first: flipped on the way
        glBlitFramebuffer(0, h, w, 0, x0, dy0, x0 + dw, dy0 + dh, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    };
    blit(0, info.topX, info.topY, info.topScale);
    blit(1, info.bottomX, info.bottomY, info.bottomScale);

    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);

    video_cb(RETRO_HW_FRAME_BUFFER_VALID, info.width, info.height, 0);
}

void Present()
{
    if (glActive)
    {
        PresentGL();
        return;
    }
    void* top = nullptr;
    void* bottom = nullptr;
    if (!nds->GPU.GetRenderer().GetFramebuffers(&top, &bottom) || !top || !bottom)
        return;
    const LayoutInfo info = CurrentLayout();
    auto blit = [&](const void* source, int x0, int y0, int screenScale) {
        if (x0 < 0)
            return;
        const u32* src = static_cast<const u32*>(source);
        if (screenScale == 1)
        {
            for (int y = 0; y < ScreenH; y++)
                memcpy(&frameBuffer[(y0 + y) * info.width + x0], &src[y * ScreenW], ScreenW * sizeof(u32));
            return;
        }
        // 2x, nearest neighbour
        for (int y = 0; y < ScreenH * 2; y++)
        {
            const u32* row = &src[(y >> 1) * ScreenW];
            u32* out = &frameBuffer[(y0 + y) * info.width + x0];
            for (int x = 0; x < ScreenW; x++)
                out[x * 2] = out[x * 2 + 1] = row[x];
        }
    };
    blit(top, info.topX, info.topY, info.topScale);
    blit(bottom, info.bottomX, info.bottomY, info.bottomScale);
    video_cb(frameBuffer, info.width, info.height, info.width * sizeof(u32));
}

// Draws nothing: what the emulation alone costs, for benchmarks (melonds_bench_null_renderer).
class NullRenderer : public Renderer
{
public:
    explicit NullRenderer(melonDS::GPU& gpu) : Renderer(gpu) {}
    bool Init() override { return true; }
    void Reset() override {}
    void Stop() override {}
    void SetRenderSettings(RendererSettings&) override {}
    void DrawScanline(u32) override {}
    void DrawSprites(u32) override {}
    void Start3DRendering() override {}
    void Finish3DRendering() override {}
    void Restart3DRendering() override {}
    void VBlank() override {}
    void VBlankEnd() override {}
    void AllocCapture(u32, u32, u32) override {}
    void SyncVRAMCapture(u32, u32, u32, bool) override {}
    bool GetFramebuffers(void** top, void** bottom) override
    {
        static u32 black[2][256 * 192] {};
        *top = black[0];
        *bottom = black[1];
        return true;
    }
};

void UseSoftwareRenderer()
{
    nds->SetRenderer(std::make_unique<SoftRenderer>(*nds));
    RendererSettings settings {1, false, false, false};
    nds->GetRenderer().SetRenderSettings(settings);
}

void GLContextReset()
{
    rebitGlCacheReset();
    if (!nds)
        return;
    presentReadFB[0] = presentReadFB[1] = 0;
    presentReadTex = 0;
    glFrames = 0;
    if (glFailed)
    {
        glActive = false;
        return;
    }
    // The renderer masks colour per draw buffer (OES_draw_buffers_indexed). A WebGL2 without that
    // extension (Android's WebView) gets split targets instead: see rebit_gl.h.
    const bool split = glSplitWanted || !rebitHasDrawBuffersIndexed();
    rebitSetSplitTargets(split);
    if (split)
    {
        // whatever the page left behind is not this renderer's error (CheckGL)
        for (int i = 0; i < 8 && glGetError() != GL_NO_ERROR; i++) {}
    }
    nds->SetRenderer(std::make_unique<GLRenderer>(*nds, false));
    glActive = dynamic_cast<GLRenderer*>(&nds->GetRenderer()) != nullptr;
    if (glActive)
    {
        RendererSettings settings {1, false, false, false};
        nds->GetRenderer().SetRenderSettings(settings);
        Log(RETRO_LOG_INFO, "melonDS: OpenGL renderer on WebGL2%s\n", !split ? ""
            : glSplitWanted ? ", split targets (melonds_gl_targets)" : ", split targets (no OES_draw_buffers_indexed)");
    }
    else
    {
        Log(RETRO_LOG_WARN, "melonDS: the OpenGL renderer did not start; software rendering\n");
    }
}

// Split targets run on WebGL2 implementations that could not all be tried (WebView's command decoder
// over each phone's driver). A GL error there means draws were refused and the picture is wrong: the
// software renderer takes over, as before split targets existed. Asked after the first frame (before
// it is shown), then rarely: glGetError waits for the GPU process.
void CheckGL()
{
    glFrames++;
    if (!rebitSplitTargets() || (glFrames != 1 && glFrames != 60 && glFrames != 600 && glFrames % 3600 != 0))
        return;
    const GLenum error = glGetError();
    if (error == GL_NO_ERROR)
        return;
    for (int i = 0; i < 8 && glGetError() != GL_NO_ERROR; i++) {}
    Log(RETRO_LOG_WARN, "melonDS: OpenGL error 0x%04x by frame %llu; software rendering\n", (unsigned)error,
        (unsigned long long)glFrames);
    glFailed = true;
    glActive = false;
    UseSoftwareRenderer();
}

void GLContextDestroy()
{
    if (nds && glActive)
        UseSoftwareRenderer();
    glActive = false;
    presentReadFB[0] = presentReadFB[1] = 0;
    presentReadTex = 0;
}

bool RequestGL()
{
    hwRender = {};
    hwRender.context_type = RETRO_HW_CONTEXT_OPENGLES3;
    hwRender.version_major = 3;
    hwRender.version_minor = 0;
    hwRender.context_reset = GLContextReset;
    hwRender.context_destroy = GLContextDestroy;
    hwRender.bottom_left_origin = true;
    hwRender.depth = false;
    hwRender.stencil = false;
    return environ_cb(RETRO_ENVIRONMENT_SET_HW_RENDER, &hwRender);
}

void DrainAudio()
{
    static s16 buffer[0x1000 * 2];
    for (;;)
    {
        int available = nds->SPU.GetOutputSize();
        if (available <= 0)
            break;
        if (available > 0x1000)
            available = 0x1000;
        const int read = nds->SPU.ReadOutput(buffer, available);
        if (read <= 0)
            break;
        // melonDS 1.x mixes 6 dB louder than the 0.9.3 core (and clips loud games such as Mario
        // Kart DS); halved, the two cores play at the same level
        for (int i = 0; i < read * 2; i++)
            buffer[i] >>= 1;
        audio_batch_cb(buffer, read);
    }
}

void Log(retro_log_level level, const char* fmt, ...)
{
    char line[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    // stderr as well: Recore's host shows the module's output, as the 0.9.3 core's printf did
    if (log_cb)
        log_cb(level, "%s", line);
    std::fputs(line, stderr);
}
}

namespace rebit
{
void FrontendLog(int level, const char* line)
{
    Log(level >= 3 ? RETRO_LOG_ERROR : level == 2 ? RETRO_LOG_WARN : RETRO_LOG_INFO, "%s", line);
}

void StoreNDSSave(const u8* data, u32 length)
{
    pendingSave.assign(data, data + length);
    saveDirty = true;
    saveTouchedMs = Platform::GetMSCount();
}

void MicOpened(bool open)
{
    micOpen = open;
}

// Written back to /system/firmware.bin, as the 0.9.3 core does: the host reads the Wi-Fi slots from
// there and keeps them with the player's DS identity, so a game's WFC user ID (and its friend codes)
// survives the session.
void StoreFirmware(const u8* data, u32 length)
{
    const std::string path = std::string(SystemDirectory()) + "/firmware.bin";
    if (std::FILE* file = std::fopen(path.c_str(), "wb"))
    {
        std::fwrite(data, 1, length, file);
        std::fclose(file);
    }
}

// The DS microphone reads at ~47.6 kHz; L2 blow noise takes priority over the 44.1 kHz host mic.
int MicRead(s16* data, int maxlength)
{
    if (!micOpen || maxlength <= 0)
        return 0;
    if (blowHeld)
    {
        constexpr int BlowLen = (int)(sizeof(mic_blow) / sizeof(mic_blow[0]));
        for (int i = 0; i < maxlength; i++)
        {
            data[i] = mic_blow[micBlowPos++];
            if (micBlowPos >= BlowLen)
                micBlowPos = 0;
        }
        return maxlength;
    }
    if (!rebitMic.is_active())
        return 0;
    constexpr double Step = 44100.0 / 47605.0;
    static s16 source[RebitMicBuffer::Capacity];
    const int wanted = (int)(maxlength * Step) + 1;
    const int got = rebitMic.read(source, wanted < RebitMicBuffer::Capacity ? wanted : RebitMicBuffer::Capacity);
    if (got <= 0)
        return 0;
    int out = 0;
    while (out < maxlength)
    {
        const int index = (int)micPhase;
        if (index >= got)
            break;
        data[out++] = source[index];
        micPhase += Step;
    }
    micPhase -= got;
    if (micPhase < 0)
        micPhase = 0;
    return out;
}
}

extern "C" EMSCRIPTEN_KEEPALIVE void rebit_mic_push(const int16_t* samples, int count)
{
    rebitMic.push(samples, count);
}

extern "C" EMSCRIPTEN_KEEPALIVE void rebit_mic_set_active(int on)
{
    rebitMic.set_active(on != 0);
    micPhase = 0;
    // the DS hears silence from now on, not what melonDS had buffered
    if (!on && nds)
        nds->Mic.ClearInput();
}

// Recore's `arm9` extension (rebit/recore/arm9_call.cpp): the host calls the game's own functions
// between frames and tells the JIT where it wrote code.

// 1 while the ARM9 waits for an interrupt (the game idles), when rebit_arm9_call can run
extern "C" EMSCRIPTEN_KEEPALIVE int rebit_arm9_idle(void)
{
    return nds && nds->ARM9.Halted == 1 ? 1 : 0;
}

// RebitCallResult (0 ok, 1 not idle, 2 arguments, 3 halted, 4 timeout), -1 without a game
extern "C" EMSCRIPTEN_KEEPALIVE int rebit_arm9_call(uint32_t func, const uint32_t* args, uint32_t count, uint32_t stackTop, uint32_t* result)
{
    if (!nds)
        return -1;
    return nds->RebitCallARM9(func, args, count, stackTop, 4000000, result);
}

// The host wrote code into main RAM (a patched function): compiled blocks there are dropped
extern "C" EMSCRIPTEN_KEEPALIVE void rebit_arm9_code_written(uint32_t address, uint32_t length)
{
    if (!nds || !nds->IsJITEnabled() || address < 0x02000000 || length > 0x400000)
        return;
    const u32 end = std::min<u32>(address + length, 0x02400000);
    for (u32 at = address & ~15u; at < end; at += 16)
        nds->JIT.CheckAndInvalidate<0, ARMJIT_Memory::memregion_MainRAM>(at);
}

RETRO_API unsigned retro_api_version(void) { return RETRO_API_VERSION; }

RETRO_API void retro_set_environment(retro_environment_t cb)
{
    environ_cb = cb;
    static const retro_variable variables[] = {
        {"melonds_screen_layout", "Screen layout; Top/Bottom|Bottom/Top|Left/Right|Right/Left|Top Only|Bottom Only|Hybrid Top|Hybrid Bottom"},
        {"melonds_touch_mode", "Touch mode; Touch|Disabled"},
        {"melonds_jit", "JIT (ARM code compiled to WebAssembly, read at load); enabled|disabled"},
        {"melonds_jit_stats", "JIT statistics in the log every 60 frames (diagnostics); disabled|enabled"},
        {"melonds_jit_branch", "JIT branch following (diagnostics); enabled|disabled"},
        {"melonds_jit_literal", "JIT literal optimisation (diagnostics); enabled|disabled"},
        {"melonds_sync_cycles", "System cycles between ARM9/ARM7 syncs: auto relaxes melonDS's 64 only while the device cannot keep full speed (diagnostics); auto|64|128|256|512"},
        {"melonds_bench_null_renderer", "No rendering at all, for benchmarks of the emulation alone (diagnostics, read at load); disabled|enabled"},
        {"melonds_jit_block_size", "JIT maximum block size (diagnostics); 32|1|2|4|8|16"},
        {"melonds_jit_cold_runs", "Interpreted runs before a JIT block compiles (diagnostics); 4|1|2|3|6|8|16|32"},
        {"melonds_jit_native", "JIT native groups (diagnostics: 1 ARM ALU, 2 ARM branch, 4 Thumb ALU, 8 Thumb branch, 16 memory, 32 register branches, 0x10000 idle loops); 0xffffffff|0|0x1|0x2|0x3|0x4|0x5|0x6|0x7|0x8|0x9|0xa|0xb|0xc|0xd|0xe|0xf|0x10|0x11|0x12|0x13|0x14|0x15|0x16|0x17|0x18|0x19|0x1a|0x1b|0x1c|0x1d|0x1e|0x1f|0x20|0x21|0x22|0x23|0x24|0x25|0x26|0x27|0x28|0x29|0x2a|0x2b|0x2c|0x2d|0x2e|0x2f|0x30|0x31|0x32|0x33|0x34|0x35|0x36|0x37|0x38|0x39|0x3a|0x3b|0x3c|0x3d|0x3e|0x3f|0x10000|0x10001|0x10002|0x10003|0x10004|0x10005|0x10006|0x10007|0x10008|0x10009|0x1000a|0x1000b|0x1000c|0x1000d|0x1000e|0x1000f|0x10010|0x10011|0x10012|0x10013|0x10014|0x10015|0x10016|0x10017|0x10018|0x10019|0x1001a|0x1001b|0x1001c|0x1001d|0x1001e|0x1001f|0x10020|0x10021|0x10022|0x10023|0x10024|0x10025|0x10026|0x10027|0x10028|0x10029|0x1002a|0x1002b|0x1002c|0x1002d|0x1002e|0x1002f|0x10030|0x10031|0x10032|0x10033|0x10034|0x10035|0x10036|0x10037|0x10038|0x10039|0x1003a|0x1003b|0x1003c|0x1003d|0x1003e|0x1003f"},
        {"melonds_opengl_renderer", "OpenGL renderer (WebGL2, read at load); disabled|enabled"},
        {"melonds_gl_targets", "OpenGL renderer's targets: split is the path for a WebGL2 without OES_draw_buffers_indexed, auto takes it only there (diagnostics, read at load); auto|split"},
        {nullptr, nullptr},
    };
    cb(RETRO_ENVIRONMENT_SET_VARIABLES, (void*)variables);
    retro_log_callback logging;
    if (cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &logging))
        log_cb = logging.log;
}

RETRO_API void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
RETRO_API void retro_set_audio_sample(retro_audio_sample_t) {}
RETRO_API void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
RETRO_API void retro_set_input_poll(retro_input_poll_t cb) { input_poll_cb = cb; }
RETRO_API void retro_set_input_state(retro_input_state_t cb) { input_state_cb = cb; }

RETRO_API void retro_init(void) {}

RETRO_API void retro_deinit(void)
{
    nds.reset();
    rebitMic.set_active(false);
    micOpen = false;
    micPhase = 0;
    blowHeld = false;
    micBlowPos = 0;
}

RETRO_API void retro_get_system_info(retro_system_info* info)
{
    memset(info, 0, sizeof(*info));
    info->library_name = "melonDS";
    info->library_version = MELONDS_VERSION;
    info->need_fullpath = false;
    info->valid_extensions = "nds";
}

RETRO_API void retro_get_system_av_info(retro_system_av_info* info)
{
    const LayoutInfo layoutInfo = CurrentLayout();
    memset(info, 0, sizeof(*info));
    info->timing.fps = 32.0 * 1024.0 * 1024.0 / 560190.0;
    info->timing.sample_rate = 32.0 * 1024.0;
    info->geometry.base_width = layoutInfo.width;
    info->geometry.base_height = layoutInfo.height;
    // the largest layout: hybrid (772x384); the render target is allocated for it
    info->geometry.max_width = HybridW;
    info->geometry.max_height = HybridH;
    info->geometry.aspect_ratio = (float)layoutInfo.width / layoutInfo.height;
}

RETRO_API void retro_set_controller_port_device(unsigned, unsigned) {}

// One step per sustained change: slower after 2 s over 13.5 ms a frame (a 60 fps frame is 16.7 ms and
// the page needs the rest), exact again after 10 s under 7 ms at the current step.
static void AdaptSync(double ms)
{
    if (syncSettleFrames > 0)
    {
        syncSettleFrames--;
        return;
    }
    syncFrameMs = syncFrameMs == 0 ? ms : syncFrameMs + (ms - syncFrameMs) * 0.05;
    s32& cycles = melonDS::RebitMaxIterationCycles;
    if (syncFrameMs > 13.5)
    {
        syncFastFrames = 0;
        if (++syncSlowFrames >= 60 && cycles < 512)
        {
            cycles *= 2;
            syncSlowFrames = 0;
            syncSettleFrames = 30;
            syncFrameMs = 0;
            Log(RETRO_LOG_INFO, "melonDS: %.1f ms a frame, CPU sync every %d cycles\n", ms, cycles);
        }
    }
    else if (syncFrameMs < 7.0)
    {
        syncSlowFrames = 0;
        if (++syncFastFrames >= 600 && cycles > 64)
        {
            cycles /= 2;
            syncFastFrames = 0;
            syncSettleFrames = 60;
            syncFrameMs = 0;
            Log(RETRO_LOG_INFO, "melonDS: %.1f ms a frame, CPU sync every %d cycles\n", ms, cycles);
        }
    }
    else
    {
        syncSlowFrames = 0;
        syncFastFrames = 0;
    }
}

static void SettleSync()
{
    syncSettleFrames = 90;
    syncSlowFrames = syncFastFrames = 0;
    syncFrameMs = 0;
}

RETRO_API void retro_reset(void)
{
    stateEpoch++;
    SettleSync();
    if (!nds)
        return;
    FlushSave(true);
    BootCart();
}

RETRO_API void retro_run(void)
{
    if (!nds)
        return;
    // the frontend draws with the shared context between frames: the GL cache starts over
    if (glActive)
        rebitGlCacheReset();
    bool updated = false;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated)
    {
        const Layout before = layout;
        ReadVariables();
        if (layout != before)
        {
            // hybrid layouts leave a corner empty: no pixels from the previous layout there
            memset(frameBuffer, 0, sizeof(frameBuffer));
            retro_system_av_info av;
            retro_get_system_av_info(&av);
            environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, &av.geometry);
        }
    }

    UpdateInput();
    // a frame the frontend will not show (fast-forward) is not presented
    int avEnable = 3;
    const bool showVideo = !environ_cb(RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE, &avEnable) || (avEnable & 1);
    const double runStarted = syncAuto ? emscripten_get_now() : 0;
    nds->RunFrame();
    framesRun++;
    stateEpoch++;
#ifdef JIT_ENABLED
    if (jitStats && framesRun % 60 == 0)
    {
        auto& compiler = nds->JIT.JITCompiler;
        Log(RETRO_LOG_INFO, "JIT: frame %llu, %u blocks compiled, %llu bytes, %u ms compiling\n",
            (unsigned long long)framesRun, compiler.BlocksCompiled, (unsigned long long)compiler.BytesEmitted,
            (unsigned)(compiler.CompileMicroseconds / 1000));
    }
#endif
    if (glActive)
        CheckGL();
    if (showVideo)
        Present();
    if (syncAuto)
        AdaptSync(emscripten_get_now() - runStarted);
    DrainAudio();
    FlushSave(false);
}

// Nintendo WFC through the Rebit proxy, always on: points WFC connection 1 at melonDS's virtual
// access point (DHCP, automatic DNS) and keeps its WFC user ID; erased slots 2 and 3 get valid
// "not configured" entries, since a bad checksum makes games reject the settings. The same patch
// as the 0.9.3 core's ConfigureRebitWfcAccessPoint (src/SPI.cpp), on 1.x's firmware buffer.
static void ConfigureWfcAccessPoint(Firmware& firmware)
{
    u8* ap = firmware.GetWifiAccessPointPosition();
    const char* ssid = WifiAP::APName;
    const bool configured = ap[0xE7] == 0x00 && !strncmp((const char*)&ap[0x40], ssid, 32) && !ap[0xC0]
        && !ap[0xC4] && !ap[0xC8] && !ap[0xD0] && ap[0xE6] == 0
        && *(u16*)&ap[0xFE] == CRC16(ap, 0xFE, 0x0000);
    if (!configured)
    {
        u8 wfcid[6];
        memcpy(wfcid, &ap[0xF0], 6);
        const bool keepid = ap[0xE7] == 0x00;
        memset(ap, 0, 0x100);
        strncpy((char*)&ap[0x40], ssid, 32);
        ap[0xE7] = 0x00; // status: normal
        ap[0xEF] = 0x01; // connection configured
        if (keepid)
            memcpy(&ap[0xF0], wfcid, 6);
        *(u16*)&ap[0xFE] = CRC16(ap, 0xFE, 0x0000);
    }
    for (u8* slot = ap + 0x100; slot <= ap + 0x200; slot += 0x100)
    {
        if (*(u16*)&slot[0xFE] == CRC16(slot, 0xFE, 0x0000))
            continue;
        memset(slot, 0, 0x100);
        slot[0xE7] = 0xFF; // status: not configured
        slot[0xEF] = 0x01;
        *(u16*)&slot[0xFE] = CRC16(slot, 0xFE, 0x0000);
    }
}

RETRO_API bool retro_load_game(const retro_game_info* game)
{
    stateEpoch++;
    SettleSync();
    if (syncAuto)
        melonDS::RebitMaxIterationCycles = 64;
    if (!game || !game->data || !game->size)
        return false;

    retro_pixel_format format = RETRO_PIXEL_FORMAT_XRGB8888;
    if (!environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format))
        return false;
    ReadVariables();

    // the name of the save: the content's base name
    std::string base = game->path ? game->path : "game.nds";
    if (const size_t slash = base.find_last_of('/'); slash != std::string::npos)
        base = base.substr(slash + 1);
    romName = base;
    if (const size_t dot = base.find_last_of('.'); dot != std::string::npos)
        base = base.substr(0, dot);
    savePath = std::string(SaveDirectory()) + "/" + base + ".sav";

    NDSArgs args;
    // melonDS's JIT with the WebAssembly back end. No fast memory (it needs memory mapping) and,
    // with branch following and idle loop detection.
    if (jitEnabled)
        args.JIT = JITArgs {(unsigned)jitMaxBlockSize, jitLiteralOptimizations, jitBranchOptimizations, false};
    else
        args.JIT = std::nullopt;
    args.OutputSampleRate = 32.0 * 1024.0;

    const std::string system = SystemDirectory();
    std::vector<u8> file;
    if (ReadFile(system + "/bios9.bin", file) && file.size() == ARM9BIOSSize)
        memcpy(args.ARM9BIOS->data(), file.data(), ARM9BIOSSize);
    else
        Log(RETRO_LOG_INFO, "ARM9 BIOS not found. Loading FreeBIOS.\n");
    if (ReadFile(system + "/bios7.bin", file) && file.size() == ARM7BIOSSize)
        memcpy(args.ARM7BIOS->data(), file.data(), ARM7BIOSSize);
    else
        Log(RETRO_LOG_INFO, "ARM7 BIOS not found. Loading FreeBIOS.\n");
    if (ReadFile(system + "/firmware.bin", file) && !file.empty())
    {
        Firmware firmware(file.data(), file.size());
        if (firmware.Buffer())
        {
            Log(RETRO_LOG_INFO, "FW: USER0 CRC16 = %s\n", firmware.GetEffectiveUserData().ChecksumValid() ? "GOOD" : "BAD");
            ConfigureWfcAccessPoint(firmware);
            args.Firmware = std::move(firmware);
        }
    }

    nds = std::make_unique<NDS>(std::move(args));
    glActive = false;
    glFailed = false;
    if (benchNullRenderer)
        nds->SetRenderer(std::make_unique<NullRenderer>(nds->GPU));
    else
    {
        nds->SetRenderer(std::make_unique<SoftRenderer>(*nds));
        if (glWanted && !RequestGL())
            Log(RETRO_LOG_WARN, "melonDS: no WebGL2 context for the OpenGL renderer; software rendering\n");
    }
    RendererSettings settings {1, false, false, false};
    nds->GetRenderer().SetRenderSettings(settings);

    std::vector<u8> save;
    pendingSave.clear();
    saveDirty = false;
    NDSCart::NDSCartArgs cartArgs {};
    if (ReadFile(savePath, save) && !save.empty())
    {
        cartArgs.SRAM = std::make_unique<u8[]>(save.size());
        memcpy(cartArgs.SRAM.get(), save.data(), save.size());
        cartArgs.SRAMLength = save.size();
    }
    // The cartridge takes Recore's own buffer: a copy made a 512 MB ROM need over 1 GB of Wasm memory
    // and old Android WebViews (AYN Thor, Chrome 109) refused it at load (Harbor #1130, #748). Recore
    // allocates it with malloc, and Emscripten's operator delete[] for u8 is free. A Recore without
    // recore_core_take_content (weak) keeps its buffer, and the cartridge gets a copy as before.
    std::unique_ptr<u8[]> rom;
    uint32_t taken = 0;
    void* data = recore_core_take_content ? recore_core_take_content(&taken) : nullptr;
    if (data)
        rom.reset(static_cast<u8*>(data)); // game->data itself (recore_load_game), game->size bytes
    else
    {
        rom = std::make_unique<u8[]>(game->size);
        memcpy(rom.get(), game->data, game->size);
    }
    auto cart = NDSCart::ParseROM(std::move(rom), (u32)game->size, nullptr, std::move(cartArgs));
    if (!cart)
    {
        Log(RETRO_LOG_ERROR, "melonDS could not parse the ROM\n");
        nds.reset();
        return false;
    }
    nds->SetNDSCart(std::move(cart));
    BootCart();

    // The game's address space for the host (Recore's memory map, The World): the DS's 4 MB of main
    // RAM at its ARM9 address. It holds the game's code, overlays, heap and data.
    static retro_memory_descriptor memoryDescriptors[1];
    memoryDescriptors[0] = {};
    memoryDescriptors[0].flags = RETRO_MEMDESC_SYSTEM_RAM;
    memoryDescriptors[0].ptr = nds->MainRAM;
    memoryDescriptors[0].start = 0x02000000;
    memoryDescriptors[0].len = 0x400000;
    retro_memory_map memoryMap {memoryDescriptors, 1};
    environ_cb(RETRO_ENVIRONMENT_SET_MEMORY_MAPS, &memoryMap);
    return true;
}

RETRO_API bool retro_load_game_special(unsigned, const retro_game_info*, size_t) { return false; }

// A state is written into one buffer kept for the session (melonDS's own Savestate would allocate
// 32 MB each time); it grows if a state ever outgrows it.
static std::vector<u8> stateBuffer;

RETRO_API void retro_unload_game(void)
{
    stateEpoch++;
    FlushSave(true);
    nds.reset();
    rebit::wfc::DeInit();
    std::vector<u8>().swap(stateBuffer);
    stateBufferEpoch = 0;
    stateBufferLength = 0;
}

RETRO_API unsigned retro_get_region(void) { return RETRO_REGION_NTSC; }

// The last serialization stays valid until the emulator moves (a frame, a load, a reset, a cheat):
// Recore asks for the size twice and then for the state, three serializations of a 6.9 MB DS state
// per save state otherwise (recore_state_size, then recore_state_save's size and state).
static u32 SerializeToBuffer();

static u32 SaveToBuffer()
{
    if (stateBufferEpoch == stateEpoch && stateBufferLength)
        return stateBufferLength;
    stateBufferLength = SerializeToBuffer();
    stateBufferEpoch = stateBufferLength ? stateEpoch : 0;
    return stateBufferLength;
}

static u32 SerializeToBuffer()
{
    if (stateBuffer.empty())
        stateBuffer.resize(8 * 1024 * 1024);
    for (;;)
    {
        Savestate state(stateBuffer.data(), stateBuffer.size(), true);
        nds->DoSavestate(&state);
        state.Finish();
        if (!state.Error)
            return state.Length();
        if (stateBuffer.size() >= 256 * 1024 * 1024)
            return 0;
        stateBuffer.resize(stateBuffer.size() * 2);
    }
}

RETRO_API size_t retro_serialize_size(void)
{
    return nds ? SaveToBuffer() : 0;
}

RETRO_API bool retro_serialize(void* data, size_t size)
{
    if (!nds)
        return false;
    const u32 length = SaveToBuffer();
    if (!length || length > size)
        return false;
    memcpy(data, stateBuffer.data(), length);
    return true;
}

RETRO_API bool retro_unserialize(const void* data, size_t size)
{
    if (!nds)
        return false;
    // melonDS checks the length in the state's header; Recore may pass a zero-padded buffer
    if (size < 12)
        return false;
    u32 length;
    memcpy(&length, (const u8*)data + 8, 4);
    if (length > size)
        return false;
    Savestate state(const_cast<void*>(data), length, false);
    if (state.Error)
        return false;
    stateEpoch++;
    SettleSync();
    return nds->DoSavestate(&state) && !state.Error;
}

RETRO_API void* retro_get_memory_data(unsigned id)
{
    return nds && id == RETRO_MEMORY_SYSTEM_RAM ? nds->MainRAM : nullptr;
}

RETRO_API size_t retro_get_memory_size(unsigned id)
{
    return nds && id == RETRO_MEMORY_SYSTEM_RAM ? 0x400000 : 0;
}

// Action Replay codes through melonDS's AREngine, which runs them in the ARM7 VBlank interrupt as a
// real Action Replay does (every frame). A code is the hex words the player pasted, in pairs, with
// spaces, '+' or new lines between them (the 0.9.3 core took ' ' and '+' and ran a code once).
RETRO_API void retro_cheat_reset(void)
{
    if (nds)
        nds->AREngine.Cheats.clear();
}

RETRO_API void retro_cheat_set(unsigned, bool enabled, const char* code)
{
    stateEpoch++;
    if (!nds || !enabled || !code)
        return;
    ARCode cheat {};
    cheat.Parent = nullptr;
    cheat.Name = code;
    cheat.Enabled = true;
    for (const char* p = code; *p;)
    {
        if (!isxdigit((unsigned char)*p))
        {
            p++;
            continue;
        }
        char* end = nullptr;
        cheat.Code.push_back((u32)strtoul(p, &end, 16));
        p = end;
    }
    if (cheat.Code.size() % 2)
        cheat.Code.pop_back(); // codes are pairs of words
    if (cheat.Code.empty())
        return;
    Log(RETRO_LOG_INFO, "melonDS: cheat with %u code lines\n", (unsigned)(cheat.Code.size() / 2));
    nds->AREngine.Cheats.push_back(std::move(cheat));
}
