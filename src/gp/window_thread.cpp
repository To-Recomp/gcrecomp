// SPDX-License-Identifier: MIT
#include "window_thread.h"

#include <cstdio>
#include <utility>

#if defined(__linux__)
#include <pthread.h>
#endif

namespace gcrecomp::gp {

namespace {

// Events that carry a pointer SDL frees itself, other than the text of text input: nobody in the game reads them, and a copy
// would outlive the memory they point to.
bool carries_foreign_pointer(Uint32 type) {
    switch (type) {
        case SDL_EVENT_DROP_FILE:
        case SDL_EVENT_DROP_TEXT:
        case SDL_EVENT_DROP_BEGIN:
        case SDL_EVENT_DROP_COMPLETE:
        case SDL_EVENT_DROP_POSITION:
        case SDL_EVENT_CLIPBOARD_UPDATE:
        case SDL_EVENT_TEXT_EDITING_CANDIDATES:
            return true;
        default:
            return false;
    }
}

// Events that arrive by the hundred per second and only carry a position: the first ones dropped when nobody picks events up.
bool is_motion(Uint32 type) {
    switch (type) {
        case SDL_EVENT_MOUSE_MOTION:
        case SDL_EVENT_FINGER_MOTION:
        case SDL_EVENT_PEN_MOTION:
        case SDL_EVENT_JOYSTICK_AXIS_MOTION:
        case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            return true;
        default:
            return false;
    }
}

constexpr size_t kMotionLimit = 4096;  // motion events are dropped beyond this many waiting events
constexpr size_t kHardLimit = 65536;   // everything is dropped beyond this many (the game's thread is not picking anything up)

}  // namespace

void WindowThread::on_close_unanswered(std::chrono::milliseconds grace, std::function<void()> unanswered) {
    std::lock_guard<std::mutex> lk(m_);
    close_grace_ = grace;
    close_unanswered_ = std::move(unanswered);
}

SDL_Window* WindowThread::start(const char* title, int width, int height, SDL_WindowFlags flags, const std::function<void()>& prepare) {
    std::unique_lock<std::mutex> lk(m_);
    if (state_ == State::Running || state_ == State::Starting) return window_;
    state_ = State::Starting;
    stop_ = false;
    error_.clear();
    window_ = nullptr;
    thread_ = std::thread([this, t = std::string(title ? title : ""), width, height, flags, prepare] { main(t, width, height, flags, prepare); });
    cv_.wait(lk, [&] { return state_ != State::Starting; });
    if (state_ == State::Failed) {
        lk.unlock();
        thread_.join();
        lk.lock();
        state_ = State::Idle;
        return nullptr;
    }
    return window_;
}

void WindowThread::main(const std::string& title, int width, int height, SDL_WindowFlags flags, const std::function<void()>& prepare) {
#if defined(__linux__)
    pthread_setname_np(pthread_self(), "gp-window");  // the name the statistics and the process tools show
#endif
    auto fail = [&](const char* what) {
        const std::string why = std::string(what) + ": " + SDL_GetError();
        SDL_Quit();
        std::lock_guard<std::mutex> lk(m_);
        error_ = why;
        state_ = State::Failed;
        cv_.notify_all();
    };
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        fail("SDL_Init failed");
        return;
    }
    if (prepare) prepare();
    SDL_Window* window = SDL_CreateWindow(title.c_str(), width, height, flags);
    if (!window) {
        fail("cannot create a window");
        return;
    }
    std::fprintf(stderr, "[gp] window thread: running\n");
    {
        std::lock_guard<std::mutex> lk(m_);
        window_ = window;
        id_ = std::this_thread::get_id();
        state_ = State::Running;
        cv_.notify_all();
    }
    std::function<void()> unanswered;
    std::chrono::milliseconds grace{0};
    {
        std::lock_guard<std::mutex> lk(m_);
        unanswered = close_unanswered_;
        grace = close_grace_;
    }
    bool close_seen = false, close_fired = false;
    std::chrono::steady_clock::time_point close_at;
    for (;;) {
        // Waking up every few milliseconds is what keeps the window answering; an event wakes it at once.
        SDL_Event e;
        if (SDL_WaitEventTimeout(&e, 4)) {
            auto take = [&](const SDL_Event& ev) {
                if (!close_seen && (ev.type == SDL_EVENT_QUIT || ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)) {
                    close_seen = true;
                    close_at = std::chrono::steady_clock::now();
                    std::fprintf(stderr, "[gp] window thread: close request seen (event %u)\n", unsigned(ev.type));
                }
                enqueue(ev);
            };
            take(e);
            while (SDL_PollEvent(&e)) take(e);
        }
        if (close_seen && !close_fired && unanswered && std::chrono::steady_clock::now() - close_at >= grace) {
            close_fired = true;
            unanswered();
        }
        std::vector<std::function<void()>> tasks;
        bool stop;
        {
            std::lock_guard<std::mutex> lk(m_);
            tasks.swap(tasks_);
            stop = stop_;
        }
        for (auto& task : tasks) task();
        if (!tasks.empty()) {
            std::lock_guard<std::mutex> lk(m_);
            tasks_done_ += unsigned(tasks.size());
            cv_.notify_all();
        }
        if (stop) break;
    }
    SDL_DestroyWindow(window);
    {
        std::lock_guard<std::mutex> lk(m_);
        window_ = nullptr;
    }
    SDL_Quit();
}

void WindowThread::enqueue(const SDL_Event& e) {
    if (carries_foreign_pointer(e.type)) return;
    Entry entry{e, {}};
    if (e.type == SDL_EVENT_TEXT_INPUT) entry.text = e.text.text ? e.text.text : "";
    else if (e.type == SDL_EVENT_TEXT_EDITING) entry.text = e.edit.text ? e.edit.text : "";
    std::lock_guard<std::mutex> lk(m_);
    if (events_.size() >= kHardLimit || (events_.size() >= kMotionLimit && is_motion(e.type))) return;
    events_.push_back(std::move(entry));
}

void WindowThread::drain(const std::function<void(SDL_Event&)>& handle) {
    std::vector<Entry> mine;
    {
        std::lock_guard<std::mutex> lk(m_);
        mine.swap(events_);
    }
    for (Entry& entry : mine) {
        if (entry.event.type == SDL_EVENT_TEXT_INPUT) entry.event.text.text = entry.text.c_str();
        else if (entry.event.type == SDL_EVENT_TEXT_EDITING) entry.event.edit.text = entry.text.c_str();
        handle(entry.event);
    }
}

void WindowThread::run(const std::function<void()>& fn) {
    std::unique_lock<std::mutex> lk(m_);
    if (state_ != State::Running) return;
    if (std::this_thread::get_id() == id_) {
        lk.unlock();
        fn();
        return;
    }
    tasks_.push_back(fn);
    const unsigned want = ++tasks_posted_;
    cv_.wait(lk, [&] { return tasks_done_ >= want || state_ != State::Running; });
}

void WindowThread::stop() {
    {
        std::lock_guard<std::mutex> lk(m_);
        if (state_ != State::Running) return;
        stop_ = true;
    }
    thread_.join();
    std::lock_guard<std::mutex> lk(m_);
    state_ = State::Idle;
    tasks_.clear();
    tasks_done_ = tasks_posted_ = 0;
}

bool WindowThread::running() const {
    std::lock_guard<std::mutex> lk(m_);
    return state_ == State::Running;
}

std::thread::id WindowThread::thread_id() const {
    std::lock_guard<std::mutex> lk(m_);
    return id_;
}

}  // namespace gcrecomp::gp
