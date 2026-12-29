// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <fmt/format.h>
#include <libretro.h>

#include "audio_core/common/common.h"
#include "audio_core/sink/sink_details.h"
#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/net/broken_pipe.h"
#include "common/recommended_settings.h"
#include "common/scm_rev.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/registered_cache.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/framebuffer_layout.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/loader/loader.h"
#include "frontend_common/boot.h"
#include "hid_core/hid_core.h"
#include "input_common/drivers/virtual_gamepad.h"
#include "input_common/main.h"
#include "lichii_libretro/libretro_sink.h"
#include "lichii_libretro/libretro_video.h"
#include "network/network.h"
#include "video_core/gpu.h"

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr u32 FramesPerSecond = 60;
constexpr u32 SampleRate = AudioCore::TargetSampleRate;
/// How long retro_run waits for the game's next frame before it repeats the last one.
constexpr auto FrameWait = 8ms;
/// libretro has no pause callback: this long without retro_run means the frontend is paused.
constexpr auto PauseAfter = 250ms;

retro_environment_t environment;
retro_video_refresh_t video_refresh;
retro_audio_sample_batch_t audio_batch;
retro_input_poll_t input_poll;
retro_input_state_t input_state;

void ShowMessage(const std::string& text) {
    LOG_INFO(Frontend, "{}", text);
    retro_message message{.msg = text.c_str(), .frames = FramesPerSecond * 6};
    environment(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
}

struct Size {
    u32 width{Layout::ScreenDocked::Width};
    u32 height{Layout::ScreenDocked::Height};

    bool operator==(const Size&) const = default;
};
Size output;   ///< Of the loaded game, from the frontend's options
Size reported; ///< The last one the frontend was told

/// The first value of each option is its default.
constexpr std::array<retro_variable, 3> Options{{
    {"lichii_console_mode", "Console mode (reload the game); Docked|Handheld"},
    {"lichii_resolution", "Resolution scale (reload the game); 1x|0.5x|0.75x|1.5x|2x|3x|4x"},
    {},
}};

std::string_view ReadOption(const char* key) {
    retro_variable variable{.key = key};
    if (!environment(RETRO_ENVIRONMENT_GET_VARIABLE, &variable) || variable.value == nullptr) {
        return {};
    }
    return variable.value;
}

void ApplyOptions() {
    const bool docked = ReadOption("lichii_console_mode") != "Handheld";
    Settings::values.use_docked_mode.SetValue(docked ? Settings::ConsoleMode::Docked
                                                     : Settings::ConsoleMode::Handheld);

    using Scale = Settings::ResolutionSetup;
    static constexpr std::array<std::pair<std::string_view, Scale>, 7> scales{{
        {"1x", Scale::Res1X},
        {"0.5x", Scale::Res1_2X},
        {"0.75x", Scale::Res3_4X},
        {"1.5x", Scale::Res3_2X},
        {"2x", Scale::Res2X},
        {"3x", Scale::Res3X},
        {"4x", Scale::Res4X},
    }};
    const auto found = std::ranges::find(scales, ReadOption("lichii_resolution"),
                                         &std::pair<std::string_view, Scale>::first);
    const Scale scale = found != scales.end() ? found->second : Scale::Res1X;
    Settings::values.resolution_setup.SetValue(scale);

    Settings::ResolutionScalingInfo info;
    Settings::TranslateResolutionInfo(scale, info);
    output = docked ? Size{} : Size{Layout::ScreenUndocked::Width, Layout::ScreenUndocked::Height};
    output = {info.ScaleUp(output.width), info.ScaleUp(output.height)};
}

/// Never shown: the renderer shares its frames in GPU memory (libretro_video.cpp).
class Window final : public Core::Frontend::EmuWindow {
public:
    explicit Window(Core::System& system_, InputCommon::InputSubsystem& input_)
        : system{system_}, input{input_} {
        window_info.type = Core::Frontend::WindowSystemType::Headless;
        shared_frames = std::make_shared<Core::Frontend::SharedFrames>();
        UpdateCurrentFramebufferLayout(output.width, output.height);
        input.Initialize();
    }

    ~Window() override {
        // The emulated controllers hold callbacks in the input drivers
        system.HIDCore().UnloadInputDevices();
        input.Shutdown();
    }

    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }

    bool IsShown() const override {
        return true;
    }

private:
    Core::System& system;
    InputCommon::InputSubsystem& input;
};

/// Everything that lives from retro_load_game to retro_unload_game.
struct Session {
    ~Session() {
        watchdog = {};
        if (system.IsPoweredOn()) {
            system.Pause();
            system.ShutdownMainProcess();
        }
        window.reset();
        Network::Shutdown();
    }

    /// Pauses the game while the frontend doesn't call retro_run (its menu is open).
    void Watch(std::stop_token stop) {
        while (!stop.stop_requested()) {
            std::this_thread::sleep_for(50ms);
            std::scoped_lock lock{pause_mutex};
            if (!paused && Clock::now() - last_run > PauseAfter) {
                system.Pause();
                paused = true;
            }
        }
    }

    void MarkRun() {
        std::scoped_lock lock{pause_mutex};
        last_run = Clock::now();
        if (paused) {
            system.Run();
            paused = false;
        }
    }

    FileSys::ManualContentProvider content; ///< The system keeps a pointer to it
    Core::System system;
    InputCommon::InputSubsystem input;
    std::unique_ptr<Window> window;
    std::string path;

    std::atomic_bool quit{};
    std::atomic_bool relaunch{};

    std::mutex pause_mutex;
    Clock::time_point last_run{};
    bool paused{};
    std::jthread watchdog;
};

std::unique_ptr<Session> session;

/// Keeps everything under <system directory>/lichii instead of the desktop frontend's profile.
bool SetUpPaths() {
    const char* system_directory = nullptr;
    if (!environment(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system_directory) ||
        system_directory == nullptr) {
        return false;
    }
    const auto root = std::filesystem::path{system_directory} / "lichii";
    if (!Common::FS::CreateDirs(root)) {
        return false;
    }
    Common::FS::SetAppDirectory(root.string());
    Common::FS::CreateEdenPaths();
    return true;
}

bool Boot(Session& s) {
    Network::Init();
    s.system.Initialize();
    s.system.ApplySettings();
    s.window = std::make_unique<Window>(s.system, s.input);

    FrontendCommon::SetUpContent(s.system, s.content);
    FrontendCommon::AddGameContent(s.system, s.content, s.path);
    s.system.GetProfileManager().ResetUserSaveFile();

    Service::AM::FrontendAppletParameters parameters{
        .applet_id = Service::AM::AppletId::Application,
    };
    const auto result = s.system.TryLoad(*s.window, s.path, parameters);
    if (result != Core::SystemResultStatus::Success) {
        constexpr auto loader_error = static_cast<u32>(Core::SystemResultStatus::ErrorLoader);
        const auto code = static_cast<u32>(result);
        if (code <= loader_error) {
            ShowMessage(fmt::format("Lichii could not start the game (error {})", code));
            return false;
        }
        const auto status = static_cast<Loader::ResultStatus>(code - loader_error);
        std::string text = "Lichii: " + Loader::GetResultStatusString(status);
        if (Loader::IsMissingKeyStatus(status)) {
            text +=
                " Keys belong in " + Common::FS::GetEdenPathString(Common::FS::EdenPath::KeysDir);
        }
        ShowMessage(text);
        return false;
    }

    FrontendCommon::StartLoadedGame(s.system);
    s.system.RegisterExitCallback([&s] { s.quit = true; });
    s.system.RegisterExecuteProgramCallback([&s](std::size_t) { s.relaunch = true; });

    if (!Libretro::StartVideo(environment, s.window->GetSharedFrames())) {
        ShowMessage("Lichii needs RetroArch's Vulkan video driver");
        return false;
    }
    s.system.Run();
    return true;
}

void UpdateInput(InputCommon::VirtualGamepad& gamepad) {
    using enum InputCommon::VirtualGamepad::VirtualButton;
    // In the order of RETRO_DEVICE_ID_JOYPAD_*. Both pads use Nintendo's layout.
    static constexpr std::array buttons{
        ButtonB, ButtonY, ButtonMinus, ButtonPlus, ButtonUp,  ButtonDown, ButtonLeft, ButtonRight,
        ButtonA, ButtonX, TriggerL,    TriggerR,   TriggerZL, TriggerZR,  StickL,     StickR,
    };
    // Player 1 only, no motion or touch. Add ports when the core has options to connect
    // controllers.
    constexpr unsigned port = 0;
    for (unsigned id = 0; id < buttons.size(); ++id) {
        gamepad.SetButtonState(port, buttons[id],
                               input_state(port, RETRO_DEVICE_JOYPAD, 0, id) != 0);
    }
    for (const int stick : {RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_INDEX_ANALOG_RIGHT}) {
        const auto axis = [stick](unsigned id) {
            return std::max(input_state(port, RETRO_DEVICE_ANALOG, stick, id) / 32767.0f, -1.0f);
        };
        // libretro's Y axis points down
        gamepad.SetStickPosition(port, stick, axis(RETRO_DEVICE_ID_ANALOG_X),
                                 -axis(RETRO_DEVICE_ID_ANALOG_Y));
    }
}

} // Anonymous namespace

unsigned retro_api_version() {
    return RETRO_API_VERSION;
}

void retro_set_environment(retro_environment_t cb) {
    environment = cb;
    auto options = Options;
    environment(RETRO_ENVIRONMENT_SET_VARIABLES, options.data());
}

void retro_set_video_refresh(retro_video_refresh_t cb) {
    video_refresh = cb;
}

void retro_set_audio_sample(retro_audio_sample_t) {}

void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) {
    audio_batch = cb;
}

void retro_set_input_poll(retro_input_poll_t cb) {
    input_poll = cb;
}

void retro_set_input_state(retro_input_state_t cb) {
    input_state = cb;
}

void retro_init() {}

void retro_deinit() {
    session.reset();
}

void retro_get_system_info(retro_system_info* info) {
    *info = {
        .library_name = "Lichii",
        .library_version = Common::g_scm_desc,
        .valid_extensions = "nsp|nsz|xci|xcz|nca|nro|nso|nup",
        .need_fullpath = true,
        .block_extract = true,
    };
}

void retro_get_system_av_info(retro_system_av_info* info) {
    reported = output;
    *info = {
        .geometry{
            .base_width = output.width,
            .base_height = output.height,
            .max_width = output.width,
            .max_height = output.height,
            .aspect_ratio = static_cast<float>(output.width) / static_cast<float>(output.height),
        },
        .timing{
            .fps = FramesPerSecond,
            .sample_rate = SampleRate,
        },
    };
}

void retro_set_controller_port_device(unsigned, unsigned) {}

bool retro_load_game(const retro_game_info* game) {
    if (game == nullptr || game->path == nullptr) {
        return false;
    }
    retro_pixel_format format = RETRO_PIXEL_FORMAT_XRGB8888;
    if (!environment(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format)) {
        return false;
    }
    if (!SetUpPaths()) {
        ShowMessage("Lichii needs a writable RetroArch system directory");
        return false;
    }
    FrontendCommon::RaiseOpenFileLimit();
    Common::Net::IgnoreBrokenPipes();

    static std::once_flag logging;
    std::call_once(logging, [] {
        Common::Log::Initialize();
        Common::Log::Start();
    });

    // Exceptions must not reach the frontend's C code.
    try {
        // What the other frontends' new configurations start with
        Settings::ApplyRecommendedSettings(Settings::values);
        Settings::values.scaling_filter.SetValue(Settings::ScalingFilter::Fsr3);
        Settings::values.players.GetValue()[0].connected = true;
        Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Vulkan);
        Settings::values.vsync_mode.SetValue(Settings::VSyncMode::Immediate);
        ApplyOptions();
        AudioCore::Sink::SetFrontendSinkFactory(&Libretro::CreateSink);

        session = std::make_unique<Session>();
        session->path = game->path;
        if (Boot(*session)) {
            return true;
        }
    } catch (const std::exception& exception) {
        ShowMessage(fmt::format("Lichii: {}", exception.what()));
    }
    session.reset();
    return false;
}

bool retro_load_game_special(unsigned, const retro_game_info*, size_t) {
    return false;
}

void retro_unload_game() {
    session.reset();
    Libretro::StopVideo();
}

void retro_run() {
    if (!session) {
        return;
    }
    Session& s = *session;
    s.MarkRun();
    if (!s.watchdog.joinable()) {
        s.watchdog = std::jthread([&s](std::stop_token stop) { s.Watch(stop); });
    }

    if (s.relaunch.exchange(false)) {
        // Closes instead of booting the program the game asked for.
        ShowMessage("This game restarts itself, which the Lichii core can't do yet");
        s.quit = true;
    }
    if (s.system.GPU().HasSyncRequestFailed()) {
        ShowMessage("Lichii: the emulated GPU stopped, see the log");
        s.quit = true;
    }
    if (s.quit.exchange(false)) {
        environment(RETRO_ENVIRONMENT_SHUTDOWN, nullptr);
        return;
    }

    // retro_reset picks up changed options
    if (reported != output) {
        retro_system_av_info info;
        retro_get_system_av_info(&info);
        environment(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO, &info);
    }

    input_poll();
    UpdateInput(*s.input.GetVirtualGamepad());

    try {
        Libretro::ShowFrame(video_refresh, FrameWait);
    } catch (const std::exception& exception) {
        ShowMessage(fmt::format("Lichii can't use RetroArch's GPU: {}", exception.what()));
        s.quit = true;
    }

    std::array<s16, SampleRate / FramesPerSecond * 2> samples;
    Libretro::MixAudio(samples);
    audio_batch(samples.data(), samples.size() / 2);
}

void retro_reset() {
    if (!session) {
        return;
    }
    const std::string path = session->path;
    session.reset();
    const retro_game_info game{.path = path.c_str()};
    if (!retro_load_game(&game)) {
        environment(RETRO_ENVIRONMENT_SHUTDOWN, nullptr);
    }
}

unsigned retro_get_region() {
    return RETRO_REGION_NTSC;
}

// The emulator has no save states.
size_t retro_serialize_size() {
    return 0;
}

bool retro_serialize(void*, size_t) {
    return false;
}

bool retro_unserialize(const void*, size_t) {
    return false;
}

void retro_cheat_reset() {}

void retro_cheat_set(unsigned, bool, const char*) {}

void* retro_get_memory_data(unsigned) {
    return nullptr;
}

size_t retro_get_memory_size(unsigned) {
    return 0;
}
