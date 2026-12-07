// SPDX-License-Identifier: MIT
//
// The thread that owns the game window.
//
// A window belongs to the thread that created it, and on Windows only that thread receives its messages: the window is
// answered (moved, resized, closed, redrawn) when that thread calls SDL's event functions, and Windows marks it "not
// responding" after about five seconds without such a call. The game's own threads cannot be that thread: the recompiled
// game runs as guest threads that take turns (src/os/threads.cpp), and the one that created the window spends long periods
// parked while another one runs, so the window stopped answering, could not be closed, and was ended by Windows.
//
// WindowThread therefore creates the window itself and does nothing else: it initialises SDL's video subsystem, creates the
// window, and keeps pulling the window's events, whatever the game's threads are doing. The game's thread picks them up with
// drain() when it is ready to handle them (gl_renderer.cpp, pump_events), as it did when it called SDL_PollEvent itself.
// The window is destroyed, and SDL shut down, on this thread too (Windows only lets the creating thread destroy a window).
#pragma once

#include <SDL3/SDL.h>

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace gcrecomp::gp {

class WindowThread {
public:
    ~WindowThread() { stop(); }

    // Starts the thread: SDL_Init(SDL_INIT_VIDEO), `prepare` (the SDL_GL_SetAttribute calls: they belong to the thread that
    // creates the window), SDL_CreateWindow. Returns the window, or nullptr (error() says why) with the thread already gone.
    SDL_Window* start(const char* title, int width, int height, SDL_WindowFlags flags, const std::function<void()>& prepare = {});

    // Before start(): when a close request (SDL_EVENT_QUIT, SDL_EVENT_WINDOW_CLOSE_REQUESTED) has not ended the process `grace` after it
    // was seen, `unanswered` is called once, on the window thread. The game normally answers within a frame (the events are handed to it
    // by drain() and it exits); this is for when it cannot: a guest thread that keeps interrupts masked never reaches the place where
    // the host looks at the window's events, and a window nobody can close is worse than a game that leaves without ceremony.
    void on_close_unanswered(std::chrono::milliseconds grace, std::function<void()> unanswered);

    // Calls `handle` for every event the thread has pulled since the last call, oldest first, on the calling thread. The
    // text of text input events stays valid during the call.
    void drain(const std::function<void(SDL_Event&)>& handle);

    // Runs `fn` on the window thread and waits for it.
    void run(const std::function<void()>& fn);

    // Destroys the window, shuts SDL down (SDL_Quit) on the window thread and ends it. Does nothing when not running.
    void stop();

    bool running() const;
    std::thread::id thread_id() const;
    const std::string& error() const { return error_; }

private:
    struct Entry {
        SDL_Event event;
        std::string text;  // the text of a text input event: SDL frees its own copy at the next poll
    };

    void main(const std::string& title, int width, int height, SDL_WindowFlags flags, const std::function<void()>& prepare);
    void enqueue(const SDL_Event& e);

    enum class State { Idle, Starting, Running, Failed };
    mutable std::mutex m_;
    std::condition_variable cv_;
    State state_ = State::Idle;
    bool stop_ = false;
    std::thread thread_;
    std::thread::id id_;
    SDL_Window* window_ = nullptr;
    std::string error_;
    std::vector<Entry> events_;
    std::vector<std::function<void()>> tasks_;
    unsigned tasks_done_ = 0, tasks_posted_ = 0;
    std::chrono::milliseconds close_grace_{0};
    std::function<void()> close_unanswered_;
};

}  // namespace gcrecomp::gp
