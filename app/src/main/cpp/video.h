#pragma once
#include <atomic>
#include <cstddef>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>
#include <android/native_window.h>
#include <media/NdkMediaCodec.h>

// Hardware decoder drawing straight onto the TV's video layer. Always shows the newest picture.
class VideoPlayer {
public:
    void setWindow(ANativeWindow *w) { window = w; }
    // Asked before each frame: how long after its timestamp sound is heard, or -1 when there is none to match.
    void setSoundDelay(std::function<int64_t()> f) { soundDelay = std::move(f); }
    void submit(const uint8_t *data, size_t len, bool hevc, uint64_t ptsNs);
    void stop();
    void logStats();

private:
    struct Packet {
        std::vector<uint8_t> data;
        bool hevc;
        uint64_t pts;
    };
    // Frames wait here, still compressed: the decoder has too few picture buffers to hold them back itself.
    static constexpr size_t MAX_QUEUE = 90;
    static constexpr int64_t SCREEN_NS = 35000000;      // from handing a picture over to seeing it, about 2 refreshes
    static constexpr int64_t MAX_HOLD_NS = 400000000;

    void feed();
    void waitForSound(uint64_t pts);
    void decode(const uint8_t *data, size_t len, bool hevc, uint64_t ptsNs);

    std::mutex lifecycle;                // one stop() or feeder start at a time
    std::mutex queueMutex;               // guards queue
    std::condition_variable queueWake;
    std::deque<Packet> queue;
    std::thread feeder;
    std::atomic<bool> feeding{false};
    std::function<int64_t()> soundDelay;
    int64_t lag = 0;                     // feeder only: decode this long after the timestamp
    bool holding = false;                // feeder only
    uint64_t lagAt = 0;                  // feeder only
    std::atomic<uint64_t> fedPts{0}, fedAt{0};
    std::atomic<int64_t> decodeNs{30000000};

    bool open(bool hevc);
    void closeLocked();
    void drain(AMediaCodec *c);
    void reportSize(AMediaCodec *c);

    std::mutex mutex;                    // guards codec, params and thread
    ANativeWindow *window = nullptr;
    AMediaCodec *codec = nullptr;
    std::thread output;
    std::atomic<bool> running{false};
    std::vector<uint8_t> sps, pps, vps;

    std::atomic<int> shown{0}, skipped{0}, lost{0};
    std::atomic<int64_t> latencySumUs{0};
    std::atomic<int> latencyMaxUs{0};
};
