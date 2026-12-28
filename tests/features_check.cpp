// SPDX-License-Identifier: MIT
// The player's capture keys, end to end on a real (offscreen) window: F12 writes a PNG of the presented frame, F11 starts and
// F11 again stops a video through ffmpeg. Needs a GL 3.3 context and, for the video, ffmpeg and ffprobe in the PATH:
//   SDL_VIDEO_DRIVER=offscreen ./features_check
// It is not part of ctest because CI machines may have no EGL and no ffmpeg (a missing ffmpeg skips the video part).
#include <SDL3/SDL.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

#include "gcrecomp/gp/gp.h"
#include "card_image.h"
#include "gl_loader.h"
#include "gcrecomp/runtime.h"
#include "gp_internal.h"
#include "runtime_features.h"
#include "test_env.h"

using namespace gcrecomp;
using namespace gcrecomp::gp;
namespace fs = std::filesystem;

static int g_failures = 0;
#define CHECK(c)                                                                       \
    do {                                                                               \
        if (!(c)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
            ++g_failures;                                                              \
        }                                                                              \
    } while (0)

static State s;

// One presented frame: an EFB copy to the XFB, which is also what swaps the window.
static void present() {
    CopyRequest r{};
    r.to_xfb = true;
    r.clear = true;
    r.w = 640;
    r.h = 480;
    renderer::copy_efb(r, s);
}

static void key(SDL_Scancode sc) {
    SDL_Event e{};
    e.type = SDL_EVENT_KEY_DOWN;
    e.key.scancode = sc;
    e.key.key = SDL_GetKeyFromScancode(sc, SDL_KMOD_NONE, false);
    e.key.down = true;
    e.key.windowID = SDL_GetWindowID(SDL_GL_GetCurrentWindow());  // the overlay's backend ignores events of no window
    e.key.timestamp = SDL_GetTicksNS();
    SDL_PushEvent(&e);
    SDL_Event up = e;
    up.type = SDL_EVENT_KEY_UP;
    up.key.down = false;
    SDL_PushEvent(&up);
}

static bool wait_for(const fs::path& dir, const char* ext, fs::path& found) {
    for (int i = 0; i < 100; ++i) {  // up to 10 s
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(dir, ec))
            if (e.path().extension() == ext && fs::file_size(e.path(), ec) > 0) {
                found = e.path();
                return true;
            }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

// FEATURES_CHECK_PAGES=dir (with FEATURES_CHECK_MANIFEST=recomplauncher.json): opens the overlay, goes through its pages and
// writes what is on the window after each one to dir/pageNN.ppm, to look at the runtime's own pages (capture, memory card,
// cheats, help) as the player sees them. The back buffer after a swap is what the driver leaves there: fine for looking.
static void write_pages(const char* dir, int count) {
    fs::create_directories(dir);
    key(SDL_SCANCODE_F1);
    for (int page = 0; page < count; ++page) {
        for (int i = 0; i < 6; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            pump_events();
            present();
        }
        int w = 1280, h = 1056;
        SDL_GetWindowSizeInPixels(SDL_GL_GetCurrentWindow(), &w, &h);
        std::vector<unsigned char> px(size_t(w) * h * 3);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        glReadBuffer(GL_BACK);
        glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, px.data());
        char name[64];
        std::snprintf(name, sizeof name, "%s/page%02d.ppm", dir, page);
        if (FILE* f = std::fopen(name, "wb")) {
            std::fprintf(f, "P6\n%d %d\n255\n", w, h);
            for (int y = h - 1; y >= 0; --y) std::fwrite(&px[size_t(y) * size_t(w) * 3], 1, size_t(w) * 3, f);
            std::fclose(f);
        }
        key(SDL_SCANCODE_PAGEDOWN);
    }
}

// What the runtime's own pages show when there is something to show: a card with two saves and a backup, a game id and a
// cheat file with a supported code (on), an unsupported one and a note, a .gci waiting in the import folder.
static void prepare_demo(const fs::path& data) {
    static const uint8_t id[6] = {'G', 'F', 'E', 'P', '0', '1'};
    card::CardImage c;
    c.create_blank((data / "card.raw").string(), 0x80000);
    card::FormatParams p;
    p.format_time = 1;
    c.format(p);
    for (const char* name : {"FEPOR_SAVE_1", "FEPOR_SAVE_2"}) {
        int f = -1;
        c.create(name, std::strlen(name), id, 2 * card::kBlockSize, 700000000, &f);
        std::vector<uint8_t> blocks(2 * card::kBlockSize, 1);
        c.write(f, blocks.data(), uint32_t(blocks.size()), 0, 700000000);
    }
    c.flush();
    set_card_image((data / "card.raw").string());
    g_card_inserted = true;
    fs::create_directories(data / "backups");
    fs::copy_file(data / "card.raw", data / "backups" / "card-20261201-181500.raw");
    for (int i = 0; i < 6; ++i) g_mem.write8(0x80000000u + uint32_t(i), id[i]);
    fs::create_directories(data / "cheats");
    std::ofstream(data / "cheats" / "GFEP01.ini")
        << "[Gecko]\n$Infinite HP [Someone]\n*Keeps the health full.\n04123456 0000270F\n$Max EXP\n0412345A 000F423F\n$Free camera [Other]\nC2123456 00000001\n12345678 00000000\n";
    fs::create_directories(data / "import");
    std::ofstream(data / "import" / "waiting.gci") << "x";
    std::ofstream(data / "settings.toml", std::ios::app) << "[cheats]\nenabled = \"Infinite HP\"\n[play]\nseconds = 45300\n";
}

int main() {
    if (!g_mem.init()) return 2;
    set_env("GCRECOMP_GP_THREADS", "0");  // everything on this thread
    const fs::path root = fs::temp_directory_path() / "features_check";
    fs::remove_all(root);
    fs::create_directories(root / "data");
    {
        std::ofstream f(root / "data" / "settings.toml");
        f << "[capture]\nscreenshot_dir = \"" << (root / "shots").generic_string() << "\"\nvideo_dir = \"" << (root / "videos").generic_string() << "\"\n";
    }
    const std::string data = (root / "data").string();
    Config config;
    config.window_width = 640;
    config.window_height = 528;
    config.data_dir = data.c_str();
    const char* manifest = std::getenv("FEATURES_CHECK_MANIFEST");
    config.manifest = manifest;
    if (const char* pages = std::getenv("FEATURES_CHECK_PAGES")) {
        config.window_width = 1920;
        config.window_height = 1080;
        prepare_demo(root / "data");
        if (const char* lang = std::getenv("FEATURES_CHECK_LANGUAGE"))
            std::ofstream(root / "data" / "settings.toml", std::ios::app) << "[overlay]\nlanguage = \"" << lang << "\"\n";
        if (!init(config)) return 2;
        write_pages(pages, 14);
        shutdown();
        return 0;
    }
    if (!init(config)) {
        std::fprintf(stderr, "cannot create a GL context (try SDL_VIDEO_DRIVER=offscreen)\n");
        return 2;
    }
    for (int i = 0; i < 3; ++i) {  // the first pumps read the settings and the keys
        present();
        pump_events();
    }

    // F12: a screenshot of the next presented frame.
    key(SDL_SCANCODE_F12);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    pump_events();
    present();
    fs::path shot;
    CHECK(wait_for(root / "shots", ".png", shot));
    if (!shot.empty()) {
        std::ifstream in(shot, std::ios::binary);
        char head[8] = {};
        in.read(head, 8);
        CHECK(std::string(head + 1, 3) == "PNG");
        std::printf("screenshot: %s (%ju bytes)\n", shot.string().c_str(), uintmax_t(fs::file_size(shot)));
    }

    // The cheat editor: a code added from the overlay lands in the game's INI and in the list, a duplicate and bad words are refused,
    // and deleting it takes it out of the file.
    {
        for (int i = 0; i < 6; ++i) g_mem.write8(0x80000000u + uint32_t(i), uint8_t("GFEP01"[i]));
        std::string error;
        CHECK(features::add_cheat("Gold", "04123456 000003E7; 0412345A 00000001", error));
        bool listed = false;
        for (const features::Cheat& c : features::cheats()) listed |= c.name == "Gold" && c.supported;
        CHECK(listed);
        CHECK(!features::add_cheat("Gold", "04123456 000003E7", error) && !features::add_cheat("Bad", "04123456", error));
        CHECK(fs::exists(root / "data" / "cheats" / "GFEP01.ini"));
        CHECK(features::remove_cheat("Gold", error));
        for (const features::Cheat& c : features::cheats()) CHECK(c.name != "Gold");
        CHECK(!features::remove_cheat("Gold", error));
    }

    // F11 twice: a video.
    if (std::system("ffmpeg -version >/dev/null 2>&1") == 0) {
        key(SDL_SCANCODE_F11);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        pump_events();
        for (int i = 0; i < 40; ++i) {
            present();
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            pump_events();
        }
        key(SDL_SCANCODE_F11);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        pump_events();
        present();
        fs::path video;
        CHECK(wait_for(root / "videos", ".mp4", video));
        shutdown();  // finishes the encoder
        if (!video.empty()) {
            const std::string cmd = "ffprobe -v error -count_frames -select_streams v:0 -show_entries stream=nb_read_frames,width,height -of csv=p=0 '" + video.string() + "' > '" + (root / "probe.txt").string() + "'";
            CHECK(std::system(cmd.c_str()) == 0);
            std::ifstream p(root / "probe.txt");
            std::string line;
            std::getline(p, line);
            std::printf("video: %s -> %s\n", video.string().c_str(), line.c_str());
            int w = 0, h = 0, frames = 0;
            CHECK(std::sscanf(line.c_str(), "%d,%d,%d", &w, &h, &frames) == 3 && w == 640 && h == 528 && frames >= 20);
        }
    } else {
        std::printf("no ffmpeg: the video part is skipped\n");
        shutdown();
    }
    fs::remove_all(root);
    if (g_failures) return 1;
    std::printf("features_check: all passed\n");
    return 0;
}
