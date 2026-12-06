// SPDX-License-Identifier: MIT
// Unit tests for the window thread (src/gp/window_thread.*): the thread that owns the game window and pulls its events, so
// that the window keeps answering Windows whatever the game's own threads are doing. Runs on SDL's dummy video driver: no
// display, no GL.
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "window_thread.h"

using gcrecomp::gp::WindowThread;

static int g_failures = 0;
#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

// Collects the events of `type` that drain() hands over (the window's own events, shown, focus and so on, are ignored) until `want`
// have come or two seconds have passed.
static std::vector<SDL_Event> collect(WindowThread& w, Uint32 type, size_t want, std::vector<std::string>* texts = nullptr) {
    std::vector<SDL_Event> got;
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (got.size() < want && std::chrono::steady_clock::now() < end) {
        w.drain([&](SDL_Event& e) {
            if (e.type != type) return;
            if (type == SDL_EVENT_TEXT_INPUT && texts) texts->push_back(e.text.text);
            got.push_back(e);
        });
        if (got.size() < want) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return got;
}

static SDL_Event user_event(Sint32 code) {
    SDL_Event e;
    SDL_zero(e);
    e.type = SDL_EVENT_USER;
    e.user.code = code;
    return e;
}

int main() {
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    WindowThread w;
    const auto caller = std::this_thread::get_id();

    // The window is made on a thread of its own, which is the one that runs what `run` is given.
    SDL_Window* win = w.start("window-thread-test", 320, 240, 0);
    CHECK(win != nullptr);
    CHECK(w.running());
    CHECK(w.thread_id() != caller);
    std::thread::id ran_on;
    w.run([&] { ran_on = std::this_thread::get_id(); });
    CHECK(ran_on == w.thread_id());

    // Events reach the caller although the caller never calls SDL_PollEvent or SDL_PumpEvents itself, in order.
    for (int i = 1; i <= 50; ++i) {
        SDL_Event e = user_event(i);
        SDL_PushEvent(&e);
    }
    std::vector<SDL_Event> got = collect(w, SDL_EVENT_USER, 50);
    CHECK(got.size() == 50);
    bool in_order = got.size() == 50;
    for (size_t i = 0; i < got.size(); ++i) in_order = in_order && got[i].type == SDL_EVENT_USER && got[i].user.code == Sint32(i + 1);
    CHECK(in_order);
    // Nothing is delivered twice.
    int again = 0;
    w.drain([&](SDL_Event& e) { again += e.type == SDL_EVENT_USER; });
    CHECK(again == 0);

    // The text of a text input event is copied: SDL frees its own at the next poll, long before the caller drains.
    {
        static const char kText[] = "\xC3\xA9t\xC3\xA9";  // "été"
        SDL_Event e;
        SDL_zero(e);
        e.type = SDL_EVENT_TEXT_INPUT;
        e.text.text = kText;
        SDL_PushEvent(&e);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));  // the window thread has polled several times since
        std::vector<std::string> texts;
        collect(w, SDL_EVENT_TEXT_INPUT, 1, &texts);
        CHECK(texts.size() == 1 && texts[0] == kText);
    }

    // The window is destroyed, and SDL shut down, by its own thread; nothing runs on it afterwards.
    w.stop();
    CHECK(!w.running());
    bool ran = false;
    w.run([&] { ran = true; });
    CHECK(!ran);
    w.stop();  // twice is fine

    // It can be started again, and a window that cannot be created ends the thread and says why (the dummy driver has no GL).
    // SDL_Quit forgot the hint: a real display driver would be used otherwise.
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    CHECK(w.start("gl", 320, 240, SDL_WINDOW_OPENGL) == nullptr);
    CHECK(!w.running());
    CHECK(!w.error().empty());
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    CHECK(w.start("again", 320, 240, 0) != nullptr);
    CHECK(w.running());
    w.stop();

    if (g_failures == 0) std::printf("window_thread_test: all passed\n");
    return g_failures == 0 ? 0 : 1;
}
