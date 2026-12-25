#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>
#include <aaudio/AAudio.h>
#include <media/NdkMediaCodec.h>

// AAC decoder feeding a ring buffer that the TV's audio output pulls from.
class AudioPlayer {
public:
    void submit(const uint8_t *data, size_t len, int ct, uint64_t ptsNs);
    void setVolume(float db);
    void flush() { flushRequested = true; }
    void stop();
    void logStats();
    // How long after its timestamp sound is heard, in ns, or -1 while nothing has been playing for a moment.
    int64_t delay() const;

private:
    static constexpr uint32_t RATE = 44100, CH = 2;
    static constexpr uint32_t CAP = 1u << 16;            // frames, about 1.5 s
    static constexpr uint32_t TARGET = RATE * 90 / 1000; // play once this much is queued
    static constexpr uint32_t LIMIT = RATE * 300 / 1000; // catch up beyond this

    bool open(int ct);
    void closeLocked();
    void collect();
    void measure(uint64_t endPtsNs);
    static aaudio_data_callback_result_t onAudio(AAudioStream *, void *self, void *out, int32_t frames);
    void fill(int16_t *out, uint32_t frames);

    std::mutex mutex;                    // guards codec, stream and format
    AMediaCodec *codec = nullptr;
    AAudioStream *stream = nullptr;
    int format = -1;
    int refused = -1;

    std::vector<int16_t> ring = std::vector<int16_t>(CAP * CH);
    std::atomic<uint32_t> wr{0}, rd{0};  // free-running frame counters
    std::atomic<bool> flushRequested{false};
    std::atomic<float> gain{1.0f};
    float gainNow = 1.0f;                // audio thread only
    std::atomic<bool> priming{true};     // written by the audio thread

    std::atomic<int> packets{0}, underruns{0}, catchups{0}, dropped{0};
    std::atomic<int64_t> heardAfter{-1};
    std::atomic<uint64_t> startedAt{0}, lastAt{0};
    int sinceMeasure = 0;
};
