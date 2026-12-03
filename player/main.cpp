#include "../ipc/ipc.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <cerrno>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <vector>

namespace {
namespace ipc = vdl::ipc;
volatile std::sig_atomic_t interrupted = 0;
void interrupt(int) { interrupted = 1; }

bool producer_alive(const ipc::Reader& reader)
{
    const auto pid = reader.producer_pid();
    return pid > 0 && pid <= static_cast<uint64_t>(std::numeric_limits<pid_t>::max()) &&
           (kill(static_cast<pid_t>(pid), 0) == 0 || errno != ESRCH);
}

void require(bool ok, const char* operation)
{
    if (!ok) throw std::runtime_error(std::string(operation) + ": " + SDL_GetError());
}

struct Options {
    std::string name = ipc::configured_name();
    bool audio = true;
    bool fullscreen = false;
    unsigned seconds = 0;
};

void usage()
{
    std::puts("Usage: virtual-decklink [--shm NAME] [--no-audio] [--fullscreen] [--seconds N]\n"
              "Reads Virtual DeckLink IPC v1 directly. Default name: /virtual-decklink\n"
              "Keys: F = fullscreen, M = mute, Escape/Q = quit\n"
              "Only one viewer may consume a shared-memory stream at a time.");
}

Options parse(int argc, char** argv)
{
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--no-audio") options.audio = false;
        else if (arg == "--fullscreen") options.fullscreen = true;
        else if (arg == "--shm" && i + 1 < argc) {
            options.name = argv[++i];
            if (!options.name.empty() && options.name[0] != '/') options.name.insert(0, "/");
        } else if (arg == "--seconds" && i + 1 < argc) {
            const std::string value = argv[++i];
            if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
                throw std::runtime_error("--seconds requires a positive integer");
            const auto seconds = std::stoull(value);
            if (!seconds || seconds > std::numeric_limits<unsigned>::max())
                throw std::runtime_error("--seconds is out of range");
            options.seconds = static_cast<unsigned>(seconds);
        } else throw std::runtime_error("Unknown or incomplete option: " + arg);
    }
    if (options.name.size() < 2 || options.name.find('/', 1) != std::string::npos)
        throw std::runtime_error("IPC name must be /NAME; IPC must be enabled");
    return options;
}

struct Player {
    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    SDL_Texture* texture = nullptr;
    SDL_AudioStream* audio = nullptr;

    ~Player()
    {
        if (audio) SDL_DestroyAudioStream(audio);
        if (texture) SDL_DestroyTexture(texture);
        if (renderer) SDL_DestroyRenderer(renderer);
        if (window) SDL_DestroyWindow(window);
        SDL_Quit();
    }

    void open(const Options& options)
    {
        require(SDL_Init(SDL_INIT_VIDEO | (options.audio ? SDL_INIT_AUDIO : 0)), "SDL_Init");
        window = SDL_CreateWindow("Virtual DeckLink — waiting for producer", 960, 540,
                                  SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY |
                                  (options.fullscreen ? SDL_WINDOW_FULLSCREEN : 0));
        require(window != nullptr, "SDL_CreateWindow");
        renderer = SDL_CreateRenderer(window, nullptr);
        require(renderer != nullptr, "SDL_CreateRenderer");
        require(SDL_SetRenderLogicalPresentation(renderer, ipc::video_width, ipc::video_height,
                                                 SDL_LOGICAL_PRESENTATION_LETTERBOX), "Logical presentation");
        // DeckLink HD UYVY uses limited-range BT.709, not SDL's SD BT.601 default.
        const auto properties = SDL_CreateProperties();
        require(properties != 0, "SDL_CreateProperties");
        const bool configured =
            SDL_SetNumberProperty(properties, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, SDL_PIXELFORMAT_UYVY) &&
            SDL_SetNumberProperty(properties, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STREAMING) &&
            SDL_SetNumberProperty(properties, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, ipc::video_width) &&
            SDL_SetNumberProperty(properties, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, ipc::video_height) &&
            SDL_SetNumberProperty(properties, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, SDL_COLORSPACE_BT709_LIMITED);
        if (configured) texture = SDL_CreateTextureWithProperties(renderer, properties);
        SDL_DestroyProperties(properties);
        require(texture != nullptr, "Create UYVY texture");
        if (options.audio) {
            const SDL_AudioSpec spec { SDL_AUDIO_S16, ipc::audio_channels, ipc::audio_rate };
            audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
            require(audio != nullptr, "SDL_OpenAudioDeviceStream");
            require(SDL_ResumeAudioStreamDevice(audio), "SDL_ResumeAudioStreamDevice");
        }
    }

    void clear_audio()
    {
        if (audio) require(SDL_ClearAudioStream(audio), "SDL_ClearAudioStream");
    }
};

int play(const Options& options)
{
    Player player;
    player.open(options);
    std::signal(SIGINT, interrupt);
    std::signal(SIGTERM, interrupt);
    std::unique_ptr<ipc::Reader> reader;
    std::vector<uint8_t> pixels(ipc::video_frame_bytes);
    std::vector<int16_t> pcm(4096 * ipc::audio_channels);
    uint64_t next_video = 0, next_audio = 0, frames = 0, samples = 0;
    Uint64 next_connect = 0, next_alive = 0, next_present = 0;
    const auto started = SDL_GetTicks();
    bool running = true, has_frame = false, muted = false, fullscreen = options.fullscreen;
    std::fprintf(stderr, "Waiting for IPC %s (protocol %u)\n", options.name.c_str(), ipc::protocol_version);

    while (running && !interrupted) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT) running = false;
            if (event.type != SDL_EVENT_KEY_DOWN || event.key.repeat) continue;
            if (event.key.key == SDLK_ESCAPE || event.key.key == SDLK_Q) running = false;
            if (event.key.key == SDLK_F) {
                fullscreen = !fullscreen;
                require(SDL_SetWindowFullscreen(player.window, fullscreen), "Fullscreen");
            }
            if (event.key.key == SDLK_M && player.audio) {
                muted = !muted;
                player.clear_audio();
                if (reader) next_audio = reader->audio_written();
            }
        }
        const auto now = SDL_GetTicks();
        if (!running || (options.seconds && now - started >= uint64_t{options.seconds} * 1000)) break;

        bool dead = false;
        if (reader && now >= next_alive) {
            next_alive = now + 500;
            dead = !producer_alive(*reader);
        }
        if (reader && (reader->producer_closed() || dead)) {
            reader.reset();
            has_frame = false;
            player.clear_audio();
            require(SDL_SetWindowTitle(player.window, "Virtual DeckLink — waiting for producer"), "Window title");
            std::fprintf(stderr, "Producer disconnected; waiting for %s\n", options.name.c_str());
            next_connect = now + 250;
        }
        if (!reader && now >= next_connect) {
            next_connect = now + 250;
            reader = ipc::Reader::open(options.name);
            if (reader && (reader->producer_closed() || !producer_alive(*reader))) reader.reset();
            if (reader) {
                reader->heartbeat();
                const auto published = reader->video_published();
                next_video = published ? published - 1 : 0;
                next_audio = reader->audio_written();
                next_alive = now;
                std::fprintf(stderr, "Connected to producer %u\n", reader->producer_pid());
                const auto title = "Virtual DeckLink — " + options.name;
                require(SDL_SetWindowTitle(player.window, title.c_str()), "Window title");
            }
        }

        bool updated = false;
        if (reader) {
            reader->heartbeat();
            if (reader->read_video(pixels.data(), &next_video)) {
                require(SDL_UpdateTexture(player.texture, nullptr, pixels.data(), ipc::video_row_bytes), "Video upload");
                has_frame = true;
                updated = true;
                ++frames;
            }
            if (player.audio && !muted) {
                const int queued = SDL_GetAudioStreamQueued(player.audio);
                require(queued >= 0, "Audio queue size");
                // This is a live monitor: bound latency after stalls instead of
                // replaying an old ring buffer behind the newest video frame.
                constexpr uint64_t target_samples = ipc::audio_rate / 25; // 40 ms
                constexpr uint64_t max_samples = ipc::audio_rate / 10;    // 100 ms
                const auto written = reader->audio_written();
                if (static_cast<unsigned>(queued) > max_samples * ipc::audio_frame_bytes ||
                    written - std::min(written, next_audio) > max_samples) {
                    player.clear_audio();
                    next_audio = written - std::min(written, target_samples);
                }
                const auto count = reader->read_audio(&next_audio, pcm.data(), pcm.size() / ipc::audio_channels);
                if (count) {
                    require(SDL_PutAudioStreamData(player.audio, pcm.data(), static_cast<int>(count * ipc::audio_frame_bytes)),
                            "Audio queue");
                    samples += count;
                }
            } else next_audio = reader->audio_written();
        }
        // Refresh on expose/resize even when the producer is paused.
        if (updated || now >= next_present) {
            require(SDL_SetRenderDrawColor(player.renderer, 0, 0, 0, 255), "Render color");
            require(SDL_RenderClear(player.renderer), "Render clear");
            if (has_frame) require(SDL_RenderTexture(player.renderer, player.texture, nullptr, nullptr), "Render texture");
            require(SDL_RenderPresent(player.renderer), "Render present");
            next_present = now + 100;
        }
        SDL_Delay(2);
    }
    std::fprintf(stderr, "Played %llu video frames and %llu stereo audio samples\n",
                 static_cast<unsigned long long>(frames), static_cast<unsigned long long>(samples));
    return 0;
}
} // namespace

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            usage();
            return 0;
        }
    }
    try { return play(parse(argc, argv)); }
    catch (const std::exception& error) {
        std::fprintf(stderr, "virtual-decklink: %s\n", error.what());
        return 1;
    }
}
