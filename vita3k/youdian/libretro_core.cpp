// youdian: the PS Vita core as a libretro core, for 游典 on a computer — played in 游典's own player like every
// other machine's (its picture drawn there, its menus, masks, filters, pads and keys 游典's). No window of its
// own: each finished frame is copied out (renderer::HeadlessDisplayHandle) and handed to the player.
//
// The game is one already where the console looks (ux0:app/<title id>, put there by 游典): the content path's
// last part is its title id. The console's storage is the pref-path in <YOUDIAN_VITA_HOME>/config.yml.

#include "libretro.h"

#include <app/functions.h>
#include <app/session_controller.h>
#include <audio/impl/sdl_audio.h>
#include <audio/state.h>
#include <config/functions.h>
#include <config/state.h>
#include <config/version.h>
#include <ctrl/ctrl.h>
#include <ctrl/state.h>
#include <dialog/state.h>
#include <display/state.h>
#include <emuenv/state.h>
#include <ime/functions.h>
#include <ime/state.h>
#include <io/state.h>
#include <modules/module_parent.h>
#include <packages/functions.h>
#include <packages/license.h>
#include <packages/pkg.h>
#include <rif2zrif.h>
#include <renderer/frame_host.h>
#include <touch/state.h>
#include <util/fs.h>
#include <util/log.h>
#include <util/string_utils.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

retro_environment_t environ_cb = nullptr;
retro_video_refresh_t video_cb = nullptr;
retro_input_poll_t input_poll_cb = nullptr;
retro_input_state_t input_state_cb = nullptr;
retro_audio_sample_batch_t audio_batch_cb = nullptr;
retro_log_printf_t log_cb = nullptr;

void say(const char *text) {
    if (log_cb)
        log_cb(RETRO_LOG_INFO, "[vita3k] %s\n", text);
    LOG_INFO("youdian core: {}", text);
}

// The frames as they come off the renderer's thread, the newest kept for retro_run.
struct Frames {
    std::mutex lock;
    std::condition_variable arrived;
    std::vector<uint8_t> pixels;
    uint32_t width = 0, height = 0, stride = 0;
    uint64_t sequence = 0;
    bool bgra = true;
} frames;

void on_frame(void *, const std::uint8_t *pixels, std::uint32_t width, std::uint32_t height, std::uint32_t stride, bool bgra) {
    std::lock_guard<std::mutex> hold(frames.lock);
    const size_t size = static_cast<size_t>(stride) * height;
    if (frames.pixels.size() != size)
        frames.pixels.resize(size);
    std::memcpy(frames.pixels.data(), pixels, size);
    frames.width = width;
    frames.height = height;
    frames.stride = stride;
    frames.bgra = bgra;
    frames.sequence++;
    frames.arrived.notify_all();
}

// The console's sound, taken off the device's mix (silence left there) and handed to the player each frame:
// stereo, 16 bits, 48 kHz.
struct Sound {
    std::mutex lock;
    std::vector<int16_t> samples; // interleaved
    double position = 0; // where in the incoming block the next 48 kHz sample falls (when resampling)
} sound;

void SDLCALL on_sound(void *, const SDL_AudioSpec *spec, float *buffer, int buflen) {
    const int channels = std::max(1, static_cast<int>(spec->channels));
    const int count = buflen / static_cast<int>(sizeof(float)) / channels;
    static bool said = false;
    if (!said) {
        said = true;
        LOG_INFO("youdian core: sound taken off the device's mix — {} Hz, {} channels, {} frames a block", spec->freq, channels, count);
    }
    const auto s16 = [](float v) { return static_cast<int16_t>(std::clamp(v, -1.f, 1.f) * 32767.f); };
    {
        std::lock_guard<std::mutex> hold(sound.lock);
        // (never more than a second kept: a player that isn't taking it — its menu open — loses the oldest)
        if (sound.samples.size() > 48000 * 2)
            sound.samples.erase(sound.samples.begin(), sound.samples.begin() + (sound.samples.size() - 48000));
        if (spec->freq == 48000) {
            for (int i = 0; i < count; i++) {
                const float *f = buffer + i * channels;
                sound.samples.push_back(s16(f[0]));
                sound.samples.push_back(s16(channels > 1 ? f[1] : f[0]));
            }
        } else {
            const double step = static_cast<double>(spec->freq) / 48000.0;
            double at = sound.position;
            for (; at < count; at += step) {
                const int i = static_cast<int>(at);
                const int j = std::min(i + 1, count - 1);
                const float t = static_cast<float>(at - i);
                const float *a = buffer + i * channels, *b = buffer + j * channels;
                sound.samples.push_back(s16(a[0] + (b[0] - a[0]) * t));
                const float ar = channels > 1 ? a[1] : a[0], br = channels > 1 ? b[1] : b[0];
                sound.samples.push_back(s16(ar + (br - ar) * t));
            }
            sound.position = at - count;
        }
    }
    std::memset(buffer, 0, static_cast<size_t>(buflen));
}

int resolution = 2;

class HostFrame final : public renderer::FrameHost {
public:
    renderer::DisplayHandle handle() const override {
        return renderer::HeadlessDisplayHandle{ on_frame, nullptr };
    }
    int drawable_width() const override { return 960 * resolution; }
    int drawable_height() const override { return 544 * resolution; }
    std::vector<std::string> font_dirs() const override {
        return { "/System/Library/Fonts/", "/System/Library/Fonts/Supplemental/", "/Library/Fonts/" };
    }
};

Root root_paths;
std::unique_ptr<EmuEnvState> emuenv;
std::unique_ptr<app::AppSessionController> controller;
HostFrame host_frame;
bool running = false;
std::string failure;

std::vector<uint8_t> shown; // the frame handed to the player last (kept: the player reads it after the call)
uint64_t shown_sequence = 0;

// The player stops calling retro_run while its menu is open or the game is paused: the console is held then
// (its threads are its own), and let go at the next call.
std::atomic<int64_t> last_run_ms{ 0 };
std::atomic<bool> held{ false };
std::atomic<bool> watching{ false };
std::thread watcher;

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void watch() {
    while (watching.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (!running || !controller)
            continue;
        if (!held.load() && now_ms() - last_run_ms.load() > 300) {
            held.store(true);
            controller->set_pause_reason(app::AppSessionPauseReason::Menu, true);
        }
    }
}

bool start_session() {
    if (emuenv)
        return true;
    try {
        app::init_paths(root_paths);
        fs::create_directories(root_paths.get_config_path());
        fs::create_directories(root_paths.get_cache_path());
        fs::create_directories(root_paths.get_log_path() / "shaderlog");
        fs::create_directories(root_paths.get_log_path() / "texturelog");
        fs::create_directories(root_paths.get_patch_path());
        fs::create_directories(root_paths.get_cheat_path());
        if (logging::init(root_paths, true) != Success) {
            failure = "the core's log could not be opened";
            return false;
        }
        LOG_INFO("{} (in 游典)", window_title);

        emuenv = std::make_unique<EmuEnvState>();
        Config cfg{};
        char arg0[] = "vita3k";
        char *argv[] = { arg0, nullptr };
        if (config::init_config(cfg, 1, argv, root_paths) != Success) {
            failure = "the core's settings could not be read";
            emuenv.reset();
            return false;
        }
        fs::create_directories(cfg.get_vita_fs_path());
        if (!app::init(*emuenv, cfg, root_paths)) {
            failure = "the console could not be set up";
            emuenv.reset();
            return false;
        }
        if (emuenv->cfg.controller_binds.empty() || emuenv->cfg.controller_binds.size() != 15
            || emuenv->cfg.controller_axis_binds.empty() || emuenv->cfg.controller_axis_binds.size() != 6)
            app::reset_controller_binding(*emuenv);
        init_libraries(*emuenv);
        if (!app::init_apps_list(*emuenv))
            LOG_ERROR("Failed to initialise apps list.");
        app::load_users(*emuenv);
        if (!app::ensure_current_user(*emuenv)) {
            failure = "the console's user could not be set up";
            emuenv.reset();
            return false;
        }
        controller = std::make_unique<app::AppSessionController>(*emuenv);
        return true;
    } catch (const std::exception &error) {
        failure = error.what();
        emuenv.reset();
        return false;
    }
}

// The settings the player shows (内核设置). The picture's are read as a game starts; the pad's and touch's as it runs.
int aniso = 1;
bool fxaa = false;
bool surface_sync = true;
bool confirm_circle = false;
int language = 11; // SCE_SYSTEM_PARAM_LANG_CHINESE_S
bool pstv = false;
bool pointer_rear = false;
bool tilt_stick = false;
bool swap_sticks = false;

std::string option(const char *key) {
    retro_variable var{ key, nullptr };
    return environ_cb && environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value ? var.value : "";
}

void read_pad_options() {
    pointer_rear = option("vita3k_touch") == "背面触摸板";
    tilt_stick = option("vita3k_tilt") == "右摇杆";
    swap_sticks = option("vita3k_swap_sticks") == "开";
}

void read_options() {
    if (const auto v = option("vita3k_resolution"); !v.empty())
        resolution = std::clamp(std::atoi(v.c_str()), 1, 4);
    const auto a = option("vita3k_aniso");
    aniso = a.empty() || a == "关" ? 1 : std::clamp(std::atoi(a.c_str()), 1, 16);
    fxaa = option("vita3k_fxaa") == "开";
    surface_sync = option("vita3k_surface_sync") != "关";
    confirm_circle = option("vita3k_confirm") == "○";
    const auto l = option("vita3k_lang");
    language = l == "繁體中文" ? 10 : l == "日本語" ? 0 : l == "English" ? 1 : l == "한국어" ? 9 : 11;
    pstv = option("vita3k_pstv") == "开";
    read_pad_options();
}

int16_t pad(unsigned id) {
    return input_state_cb ? input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, id) : 0;
}

float stick(unsigned index, unsigned id) {
    if (!input_state_cb)
        return 0.f;
    const float v = input_state_cb(0, RETRO_DEVICE_ANALOG, index, id) / 32767.f;
    return std::abs(v) < 0.12f ? 0.f : std::clamp(v, -1.f, 1.f);
}

void read_input() {
    if (input_poll_cb)
        input_poll_cb();
    uint32_t common = 0;
    if (pad(RETRO_DEVICE_ID_JOYPAD_SELECT)) common |= SCE_CTRL_SELECT;
    if (pad(RETRO_DEVICE_ID_JOYPAD_START)) common |= SCE_CTRL_START;
    if (pad(RETRO_DEVICE_ID_JOYPAD_UP)) common |= SCE_CTRL_UP;
    if (pad(RETRO_DEVICE_ID_JOYPAD_RIGHT)) common |= SCE_CTRL_RIGHT;
    if (pad(RETRO_DEVICE_ID_JOYPAD_DOWN)) common |= SCE_CTRL_DOWN;
    if (pad(RETRO_DEVICE_ID_JOYPAD_LEFT)) common |= SCE_CTRL_LEFT;
    if (pad(RETRO_DEVICE_ID_JOYPAD_X)) common |= SCE_CTRL_TRIANGLE;
    if (pad(RETRO_DEVICE_ID_JOYPAD_A)) common |= SCE_CTRL_CIRCLE;
    if (pad(RETRO_DEVICE_ID_JOYPAD_B)) common |= SCE_CTRL_CROSS;
    if (pad(RETRO_DEVICE_ID_JOYPAD_Y)) common |= SCE_CTRL_SQUARE;
    uint32_t buttons = common, ext = common;
    const bool l = pad(RETRO_DEVICE_ID_JOYPAD_L), r = pad(RETRO_DEVICE_ID_JOYPAD_R);
    if (l) { buttons |= SCE_CTRL_L; ext |= SCE_CTRL_L1; }
    if (r) { buttons |= SCE_CTRL_R; ext |= SCE_CTRL_R1; }
    if (pad(RETRO_DEVICE_ID_JOYPAD_L2)) ext |= SCE_CTRL_L2;
    if (pad(RETRO_DEVICE_ID_JOYPAD_R2)) ext |= SCE_CTRL_R2;
    if (pad(RETRO_DEVICE_ID_JOYPAD_L3)) ext |= SCE_CTRL_L3;
    if (pad(RETRO_DEVICE_ID_JOYPAD_R3)) ext |= SCE_CTRL_R3;
    {
        std::lock_guard<std::mutex> hold(emuenv->ctrl.mutex);
        auto &kb = emuenv->ctrl.keyboard_state;
        kb.buttons = buttons;
        kb.buttons_ext = ext;
        float lx = stick(RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X), ly = stick(RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y);
        float rx = stick(RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X), ry = stick(RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y);
        if (swap_sticks) {
            std::swap(lx, rx);
            std::swap(ly, ry);
        }
        // 体感: the right stick tilts the console (its own stick is then at rest for the game)
        emuenv->touch.youdian_tilt_on = tilt_stick;
        emuenv->touch.youdian_tilt_x = rx;
        emuenv->touch.youdian_tilt_y = ry;
        if (tilt_stick)
            rx = ry = 0.f;
        kb.axes[0] = lx;
        kb.axes[1] = ly;
        kb.axes[2] = rx;
        kb.axes[3] = ry;
    }
    // The pointer held on the picture: the front touch screen.
    if (input_state_cb) {
        const bool down = input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED) != 0;
        const float px = (input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_X) + 32767.f) / 65534.f;
        const float py = (input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_Y) + 32767.f) / 65534.f;
        auto &touch = emuenv->touch;
        touch.renderer_focused = true;
        touch.mouse_x = emuenv->display.viewport_x + px * emuenv->display.viewport_w;
        touch.mouse_y = emuenv->display.viewport_y + py * emuenv->display.viewport_h;
        // (held on the picture: the front screen, or — 鼠标点画面当作 › 背面触摸板, or the mouse's right button where the
        // player hands it over — the rear touch pad)
        const bool right = input_state_cb(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_RIGHT) != 0;
        touch.mouse_button_left = down && !pointer_rear;
        touch.mouse_button_right = (down && pointer_rear) || right;
        // the console's own dialogs (a save's, a message's) take the pointer in the screen's 960 x 544
        auto &mouse = emuenv->ctrl.overlay_mouse;
        mouse.x.store(px * 960.f, std::memory_order_relaxed);
        mouse.y.store(py * 544.f, std::memory_order_relaxed);
        mouse.pressed.store(down, std::memory_order_relaxed);
    }
}

// The sound backend goes with SDL (its device is SDL's): made again by the next game.
void drop_sound() {
    if (emuenv && emuenv->audio.adapter) {
        emuenv->audio.adapter.reset();
        emuenv->audio.audio_backend.clear();
    }
    std::lock_guard<std::mutex> hold(sound.lock);
    sound.samples.clear();
    sound.position = 0;
}

void end_session() {
    if (!running)
        return;
    running = false;
    watching.store(false);
    if (watcher.joinable())
        watcher.join();
    controller->stop(app::AppSessionStopReason::UserRequest);
    drop_sound();
    SDL_Quit();
    held.store(false);
}

} // namespace

extern "C" {

RETRO_API unsigned retro_api_version(void) { return RETRO_API_VERSION; }

RETRO_API void retro_set_environment(retro_environment_t cb) {
    environ_cb = cb;
    static const retro_variable variables[] = {
        { "vita3k_resolution", "分辨率; 2x|1x|3x|4x" },
        { "vita3k_aniso", "各向异性过滤; 关|2x|4x|8x|16x" },
        { "vita3k_fxaa", "抗锯齿（FXAA）; 关|开" },
        { "vita3k_surface_sync", "表面同步（关掉更快，个别画面效果会错）; 开|关" },
        { "vita3k_lang", "系统语言; 简体中文|繁體中文|日本語|English|한국어" },
        { "vita3k_confirm", "系统对话框的确认键; ✕|○" },
        { "vita3k_touch", "鼠标点画面当作; 正面屏幕|背面触摸板" },
        { "vita3k_tilt", "体感（陀螺仪）; 关|右摇杆" },
        { "vita3k_swap_sticks", "左右摇杆对调; 关|开" },
        { "vita3k_pstv", "PS TV 模式; 关|开" },
        { nullptr, nullptr },
    };
    cb(RETRO_ENVIRONMENT_SET_VARIABLES, const_cast<retro_variable *>(variables));
    retro_log_callback logging_cb{};
    if (cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &logging_cb))
        log_cb = logging_cb.log;
}

RETRO_API void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
RETRO_API void retro_set_audio_sample(retro_audio_sample_t) {}
RETRO_API void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
RETRO_API void retro_set_input_poll(retro_input_poll_t cb) { input_poll_cb = cb; }
RETRO_API void retro_set_input_state(retro_input_state_t cb) { input_state_cb = cb; }

RETRO_API void retro_init(void) {}
RETRO_API void retro_deinit(void) {}

RETRO_API void retro_get_system_info(struct retro_system_info *info) {
    std::memset(info, 0, sizeof(*info));
    info->library_name = "Vita3K (游典)";
    info->library_version = app_version;
    info->valid_extensions = "";
    info->need_fullpath = true;
    info->block_extract = true;
}

RETRO_API void retro_get_system_av_info(struct retro_system_av_info *info) {
    std::memset(info, 0, sizeof(*info));
    info->geometry.base_width = 960 * resolution;
    info->geometry.base_height = 544 * resolution;
    info->geometry.max_width = 960 * 4;
    info->geometry.max_height = 544 * 4;
    info->geometry.aspect_ratio = 960.f / 544.f;
    info->timing.fps = 59.94;
    info->timing.sample_rate = 48000.0;
}

RETRO_API void retro_set_controller_port_device(unsigned, unsigned) {}
RETRO_API void retro_reset(void) {}

RETRO_API bool retro_load_game(const struct retro_game_info *game) {
    if (!game || !game->path) {
        failure = "no game given";
        return false;
    }
    retro_pixel_format format = RETRO_PIXEL_FORMAT_XRGB8888;
    if (!environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format)) {
        failure = "the player takes no XRGB8888 picture";
        return false;
    }
    read_options();

    std::string path = game->path;
    while (!path.empty() && path.back() == '/')
        path.pop_back();
    const std::string title_id = path.substr(path.find_last_of('/') + 1);

    youdian_audio_postmix = audio_batch_cb ? on_sound : nullptr;
    if (!start_session()) {
        say(("not started: " + failure).c_str());
        return false;
    }

    say(("settings: 分辨率 " + option("vita3k_resolution") + " · 各向异性 " + option("vita3k_aniso") + " · FXAA " + option("vita3k_fxaa") + " · 语言 " + option("vita3k_lang")
        + " · 确认键 " + option("vita3k_confirm") + " · 点画面 " + option("vita3k_touch") + " · 体感 " + option("vita3k_tilt") + " · 摇杆对调 " + option("vita3k_swap_sticks") + " · PS TV " + option("vita3k_pstv")).c_str());

    // Sound through SDL; pads and keys are the player's own (none of SDL's), and its signals stay 游典's.
    SDL_SetMainReady();
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (!SDL_Init(SDL_INIT_AUDIO)) {
        failure = std::string("SDL: ") + SDL_GetError();
        say(failure.c_str());
        return false;
    }

    // (the settings, into the core's own — both what it keeps and what this game runs on)
    for (auto *c : { static_cast<Config::CurrentConfig *>(&emuenv->cfg.current_config) }) {
        c->resolution_multiplier = static_cast<float>(resolution);
        c->anisotropic_filtering = aniso;
        c->screen_filter = fxaa ? "FXAA" : "Bilinear";
        c->disable_surface_sync = !surface_sync;
        c->sys_lang = language;
        c->sys_button = confirm_circle ? 0 : 1; // SCE_SYSTEM_PARAM_ENTER_BUTTON_CIRCLE / _CROSS
        c->pstv_mode = pstv;
    }
    emuenv->cfg.resolution_multiplier = static_cast<float>(resolution);
    emuenv->cfg.anisotropic_filtering = aniso;
    emuenv->cfg.screen_filter = fxaa ? "FXAA" : "Bilinear";
    emuenv->cfg.disable_surface_sync = !surface_sync;
    emuenv->cfg.sys_lang = language;
    emuenv->cfg.sys_button = confirm_circle ? 0 : 1;
    emuenv->cfg.pstv_mode = pstv;

    app::init_apps_list(*emuenv);
    AppLaunchRequest request{ .app_path = title_id };
    const auto fail = [&](const char *what) {
        failure = what;
        say(what);
        controller->stop(app::AppSessionStopReason::LaunchFailure);
        drop_sound();
        SDL_Quit();
        return false;
    };
    if (!controller->begin_launch(request, true))
        return fail("the game isn't where the console looks (ux0:app)");
    if (!controller->initialize_renderer(host_frame))
        return fail("the picture could not be started (Vulkan)");
    if (!controller->initialize_runtime())
        return fail("the console's system could not be started");
    if (!controller->load_and_run())
        return fail("the game could not be loaded");

    running = true;
    shown_sequence = 0;
    last_run_ms.store(now_ms());
    held.store(false);
    watching.store(true);
    watcher = std::thread(watch);
    say(("running " + title_id + " — " + emuenv->current_app_title).c_str());
    return true;
}

RETRO_API bool retro_load_game_special(unsigned, const struct retro_game_info *, size_t) { return false; }

RETRO_API void retro_unload_game(void) { end_session(); }

RETRO_API void retro_run(void) {
    if (!running)
        return;
    last_run_ms.store(now_ms());
    if (held.exchange(false))
        controller->set_pause_reason(app::AppSessionPauseReason::Menu, false);
    bool changed = false;
    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &changed) && changed)
        read_pad_options();
    read_input();

    unsigned width = 0, height = 0, stride = 0;
    bool fresh = false;
    {
        std::unique_lock<std::mutex> hold(frames.lock);
        if (frames.sequence == shown_sequence)
            frames.arrived.wait_for(hold, std::chrono::milliseconds(6));
        width = frames.width;
        height = frames.height;
        stride = frames.stride;
        if (frames.sequence != shown_sequence && width) {
            shown_sequence = frames.sequence;
            shown.resize(frames.pixels.size());
            if (frames.bgra) {
                std::memcpy(shown.data(), frames.pixels.data(), frames.pixels.size());
            } else {
                const uint8_t *in = frames.pixels.data();
                uint8_t *out = shown.data();
                for (size_t i = 0; i + 3 < frames.pixels.size(); i += 4) {
                    out[i] = in[i + 2];
                    out[i + 1] = in[i + 1];
                    out[i + 2] = in[i];
                    out[i + 3] = 0xFF;
                }
            }
            fresh = true;
        }
    }
    if (video_cb && width)
        video_cb(fresh ? shown.data() : nullptr, width, height, stride);
    if (audio_batch_cb) {
        static std::vector<int16_t> out;
        {
            std::lock_guard<std::mutex> hold(sound.lock);
            out.swap(sound.samples);
            sound.samples.clear();
        }
        if (!out.empty())
            audio_batch_cb(out.data(), out.size() / 2);
        out.clear();
    }
}

RETRO_API size_t retro_serialize_size(void) { return 0; }
RETRO_API bool retro_serialize(void *, size_t) { return false; }
RETRO_API bool retro_unserialize(const void *, size_t) { return false; }
RETRO_API void retro_cheat_reset(void) {}
RETRO_API void retro_cheat_set(unsigned, bool, const char *) {}
RETRO_API unsigned retro_get_region(void) { return RETRO_REGION_NTSC; }
RETRO_API void *retro_get_memory_data(unsigned) { return nullptr; }
RETRO_API size_t retro_get_memory_size(unsigned) { return 0; }

// The member's firmware file (PSVUPDAT.PUP / PSP2UPDAT.PUP) installed into the console's storage, as the handhelds'
// first-time step does: its version, "" when it couldn't be. Blocks (minutes for the large one); how far it is
// can be asked from another thread meanwhile. Not while a game runs.
static std::atomic<int> firmware_percent{ 0 };
static std::string firmware_version;

RETRO_API const char *youdian_vita_install_firmware(const char *pup_path) {
    firmware_version.clear();
    firmware_percent.store(0);
    if (running || !pup_path || !start_session())
        return "";
    try {
        firmware_version = install_pup(emuenv->vita_fs_path, fs_utils::utf8_to_path(pup_path), [](uint32_t percent) {
            firmware_percent.store(static_cast<int>(percent));
        });
    } catch (const std::exception &error) {
        LOG_ERROR("youdian core: firmware {} not installed: {}", pup_path, error.what());
        firmware_version.clear();
    }
    if (firmware_version.empty())
        LOG_ERROR("youdian core: firmware not installed from {}", pup_path);
    else
        LOG_INFO("youdian core: firmware {} installed from {}", firmware_version, pup_path);
    firmware_percent.store(100);
    return firmware_version.c_str();
}

RETRO_API int youdian_vita_firmware_progress(void) { return firmware_percent.load(); }

// A .pkg as the console's store hands a game out, installed by the core into ux0:app with its licence — the
// handhelds' first-time step for one. Its licence as a zRIF string: the one the core finds for it (installed
// before, or beside it), else ""; a work.bin / .rif turned into one. The install blocks; how far it is can be
// asked from another thread (youdian_vita_firmware_progress). Not while a game runs.
static std::string pkg_text;

RETRO_API const char *youdian_vita_pkg_zrif(const char *pkg_path) {
    pkg_text.clear();
    if (running || !pkg_path || !start_session())
        return "";
    try {
        pkg_text = find_pkg_zrif(fs_utils::utf8_to_path(pkg_path), emuenv->vita_fs_path);
    } catch (const std::exception &error) {
        LOG_ERROR("youdian core: no licence found for {}: {}", pkg_path, error.what());
    }
    return pkg_text.c_str();
}

RETRO_API const char *youdian_vita_rif_to_zrif(const char *rif_path) {
    pkg_text.clear();
    if (!rif_path)
        return "";
    try {
        fs::ifstream file(fs_utils::utf8_to_path(rif_path), std::ios::in | std::ios::binary | std::ios::ate);
        if (file.is_open())
            pkg_text = rif2zrif(file);
    } catch (const std::exception &error) {
        LOG_ERROR("youdian core: licence {} not read: {}", rif_path, error.what());
    }
    return pkg_text.c_str();
}

RETRO_API int youdian_vita_install_pkg(const char *pkg_path, const char *zrif) {
    firmware_percent.store(0);
    if (running || !pkg_path || !zrif || !start_session())
        return 0;
    bool done = false;
    try {
        std::string licence = zrif;
        done = install_pkg(fs_utils::utf8_to_path(pkg_path), *emuenv, licence, [](float percent) {
            firmware_percent.store(static_cast<int>(percent));
        });
    } catch (const std::exception &error) {
        LOG_ERROR("youdian core: {} not installed: {}", pkg_path, error.what());
    }
    if (done) {
        LOG_INFO("youdian core: {} installed", pkg_path);
        app::init_apps_list(*emuenv);
    } else {
        LOG_ERROR("youdian core: {} not installed (wrong licence, or the file isn't whole)", pkg_path);
    }
    firmware_percent.store(100);
    return done ? 1 : 0;
}

// The console asking for text (a name to type — its own keyboard, or a game's text box): the host shows a field of
// its own. 1 while it asks; the text so far; the text typed handed back and entered; or closed without.
static std::string ime_text;

static bool ime_dialog_running() {
    return emuenv->common_dialog.type == IME_DIALOG && emuenv->common_dialog.status == SCE_COMMON_DIALOG_STATUS_RUNNING;
}

RETRO_API int youdian_vita_ime_active(void) {
    return running && emuenv && (emuenv->ime.state || ime_dialog_running()) ? 1 : 0;
}

RETRO_API const char *youdian_vita_ime_text(void) {
    ime_text.clear();
    if (running && emuenv) {
        std::lock_guard<std::mutex> hold(emuenv->ime.mutex);
        ime_text = string_utils::utf16_to_utf8(emuenv->ime.str);
    }
    return ime_text.c_str();
}

RETRO_API void youdian_vita_ime_submit(const char *utf8) {
    if (!youdian_vita_ime_active())
        return;
    std::string text;
    for (const char *c = utf8 ? utf8 : ""; *c; ++c) {
        if (*c != '\n' && *c != '\r')
            text.push_back(*c);
    }
    {
        // what's there replaced by what was typed
        std::lock_guard<std::mutex> hold(emuenv->ime.mutex);
        for (size_t i = emuenv->ime.str.size() + 1; i > 0; i--)
            ime_cursor_right(emuenv->ime);
        for (size_t i = emuenv->ime.str.size(); i > 0; i--)
            ime_backspace(emuenv->ime);
        if (!text.empty())
            ime_commit_text(emuenv->ime, string_utils::utf8_to_utf16(text));
    }
    if (ime_dialog_running()) {
        auto &dialog = emuenv->common_dialog;
        auto &ime = emuenv->ime;
        std::lock_guard<std::recursive_mutex> dialog_lock(dialog.mutex);
        std::lock_guard<std::mutex> ime_lock(ime.mutex);
        const size_t length = std::min(static_cast<size_t>(ime.str.length()), static_cast<size_t>(dialog.ime.max_length));
        if (dialog.ime.result) {
            std::memcpy(dialog.ime.result, ime.str.c_str(), length * sizeof(uint16_t));
            dialog.ime.result[length] = 0;
        }
        std::snprintf(dialog.ime.text, sizeof(dialog.ime.text), "%s", string_utils::utf16_to_utf8(ime.str).c_str());
        dialog.ime.status = SCE_IME_DIALOG_BUTTON_ENTER;
        dialog.status = SCE_COMMON_DIALOG_STATUS_FINISHED;
        dialog.result = SCE_COMMON_DIALOG_RESULT_OK;
    } else {
        std::lock_guard<std::mutex> hold(emuenv->ime.mutex);
        emuenv->ime.push_event(SCE_IME_EVENT_PRESS_ENTER);
    }
}

RETRO_API void youdian_vita_ime_cancel(void) {
    if (!youdian_vita_ime_active())
        return;
    if (ime_dialog_running()) {
        auto &dialog = emuenv->common_dialog;
        std::lock_guard<std::recursive_mutex> dialog_lock(dialog.mutex);
        dialog.ime.status = SCE_IME_DIALOG_BUTTON_CLOSE;
        dialog.status = SCE_COMMON_DIALOG_STATUS_FINISHED;
        dialog.result = SCE_COMMON_DIALOG_RESULT_USER_CANCELED;
    } else {
        std::lock_guard<std::mutex> hold(emuenv->ime.mutex);
        emuenv->ime.push_event(SCE_IME_EVENT_PRESS_CLOSE);
    }
}

// What went wrong in retro_load_game, for the player to say.
RETRO_API const char *youdian_vita_failure(void) { return failure.c_str(); }
// Frames the game has shown so far (its own count, whatever the player has taken).
RETRO_API unsigned long long youdian_vita_frames(void) {
    std::lock_guard<std::mutex> hold(frames.lock);
    return frames.sequence;
}

} // extern "C"
