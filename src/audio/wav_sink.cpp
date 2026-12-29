// SPDX-License-Identifier: MIT
//
// WAV dump: a sink decorator that also writes what is played to a file, to check the audio
// without listening (GCRECOMP_DUMP_AUDIO=file.wav).
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

#include "gcrecomp/audio/audio_sink.h"

namespace gcrecomp::audio {

namespace {

constexpr uint32_t kHeaderBytes = 44;

std::atomic<uint64_t> g_dumped_frames{0};  // blocks submitted to a dump sink, in frames of the file's rate
std::atomic<uint32_t> g_dump_rate{0};      // the rate of the file (0: nothing submitted yet)

void put32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));
}
void put16(uint8_t* p, uint16_t v) {
    p[0] = uint8_t(v);
    p[1] = uint8_t(v >> 8);
}

// The guest thread only converts and queues the block; a thread of its own writes the queue and the header every 100 ms. The first
// version wrote the file itself at every block (a seek, the data, a seek, the header and a flush: five calls into the file system
// every 3 ms), and on a Windows machine with real-time protection those stalled the guest thread for milliseconds at a time, often
// enough to put holes in the movie's sound: the dump disturbed what it measured.
class WavDumpSink final : public AudioSink {
public:
    WavDumpSink(std::unique_ptr<AudioSink> inner, std::FILE* file) : inner_(std::move(inner)), file_(file) {}
    ~WavDumpSink() override { finish(); }

    bool open(uint32_t sample_rate) override {
        rate_ = sample_rate;
        return inner_->open(sample_rate);
    }
    void close() override {
        finish();
        inner_->close();
    }
    bool set_sample_rate(uint32_t sample_rate) override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!started_) rate_ = sample_rate;
        }
        return inner_->set_sample_rate(sample_rate);
    }
    void submit(const int16_t* interleaved, size_t frames) override {
        inner_->submit(interleaved, frames);
        if (!file_) return;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_) {
            started_ = true;
            g_dump_rate = rate_;
            write_header();  // the file is a valid, empty WAV from the first block on
            writer_ = std::thread([this] { run(); });
        }
        g_dumped_frames += frames;
        const size_t at = pending_.size();
        pending_.resize(at + frames * 4);
        for (size_t i = 0; i < frames * 2; ++i) put16(&pending_[at + 2 * i], uint16_t(interleaved[i]));
    }
    size_t queued_frames() override { return inner_->queued_frames(); }
    void set_volume(float gain) override { inner_->set_volume(gain); }
    bool set_device(const std::string& name) override { return inner_->set_device(name); }

private:
    // Called with mutex_ held, or by the writer after it has taken its copy.
    void write_header() {
        uint8_t h[kHeaderBytes] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' '};
        put32(h + 4, 36 + data_bytes_);
        put32(h + 16, 16);
        put16(h + 20, 1);  // PCM
        put16(h + 22, 2);  // stereo
        put32(h + 24, rate_);
        put32(h + 28, rate_ * 4);
        put16(h + 32, 4);
        put16(h + 34, 16);
        h[36] = 'd';
        h[37] = 'a';
        h[38] = 't';
        h[39] = 'a';
        put32(h + 40, data_bytes_);
        std::fseek(file_, 0, SEEK_SET);
        std::fwrite(h, 1, sizeof h, file_);
        std::fflush(file_);
    }
    // Appends what is queued and brings the header up to date.
    void flush_pending(std::unique_lock<std::mutex>& lock) {
        std::vector<uint8_t> out;
        out.swap(pending_);
        lock.unlock();
        std::fseek(file_, 0, SEEK_END);
        std::fwrite(out.data(), 1, out.size(), file_);
        lock.lock();
        data_bytes_ += uint32_t(out.size());
        write_header();
    }
    void run() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!stop_) {
            wake_.wait_for(lock, std::chrono::milliseconds(100), [this] { return stop_; });
            if (!pending_.empty()) flush_pending(lock);
        }
    }
    void finish() {
        if (!file_) return;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            stop_ = true;
        }
        wake_.notify_all();
        if (writer_.joinable()) writer_.join();
        std::unique_lock<std::mutex> lock(mutex_);
        if (!pending_.empty()) flush_pending(lock);
        if (!started_) write_header();
        std::fclose(file_);
        file_ = nullptr;
    }

    std::unique_ptr<AudioSink> inner_;
    std::FILE* file_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::thread writer_;
    std::vector<uint8_t> pending_;
    bool stop_ = false;
    uint32_t rate_ = 32000;
    uint32_t data_bytes_ = 0;
    bool started_ = false;
};

}  // namespace

double wav_dump_seconds() {
    const uint32_t rate = g_dump_rate;
    return rate ? double(g_dumped_frames.load()) / rate : -1.0;
}

std::unique_ptr<AudioSink> make_wav_dump_sink(std::unique_ptr<AudioSink> inner, const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        std::fprintf(stderr, "[AI] cannot create %s: audio is not dumped\n", path.c_str());
        return inner;
    }
    return std::make_unique<WavDumpSink>(std::move(inner), f);
}

}  // namespace gcrecomp::audio
