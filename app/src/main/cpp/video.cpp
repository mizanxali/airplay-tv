#include "video.h"
#include "common.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <sys/resource.h>
#include <media/NdkMediaFormat.h>

namespace {

// Offset of the next 00 00 00 01 at or after `from`, or len.
size_t nextStart(const uint8_t *d, size_t len, size_t from) {
    for (size_t i = from; i + 4 <= len; i++) {
        if (d[i + 2] > 1) { i += 2; continue; }
        if (!d[i] && !d[i + 1] && !d[i + 2] && d[i + 3] == 1) return i;
    }
    return len;
}

}  // namespace

void VideoPlayer::submit(const uint8_t *d, size_t len, bool hevc, uint64_t ptsNs) {
    if (!feeding) {
        std::lock_guard<std::mutex> life(lifecycle);
        if (feeder.joinable()) feeder.join();
        feeding = true;
        feeder = std::thread(&VideoPlayer::feed, this);
    }
    std::unique_lock<std::mutex> lock(queueMutex);
    // A full queue blocks the network thread, so the sender slows down instead of frames being lost.
    queueWake.wait(lock, [this] { return !feeding || queue.size() < MAX_QUEUE; });
    if (!feeding) return;
    queue.push_back({std::vector<uint8_t>(d, d + len), hevc, ptsNs ? ptsNs : clockNow()});
    queueWake.notify_all();
}

void VideoPlayer::feed() {
    holding = false;
    while (feeding) {
        Packet p;
        {
            std::unique_lock<std::mutex> lock(queueMutex);
            queueWake.wait(lock, [this] { return !feeding || !queue.empty(); });
            if (!feeding) break;
            p = std::move(queue.front());
            queue.pop_front();
            queueWake.notify_all();
        }
        waitForSound(p.pts);
        if (feeding) decode(p.data.data(), p.data.size(), p.hevc, p.pts);
    }
}

// The TV's sound comes out much later than its picture, so while sound plays the picture waits for it. The wait
// grows and shrinks at a tenth of real time, which is not visible, and is gone when there is no sound.
void VideoPlayer::waitForSound(uint64_t pts) {
    uint64_t now = clockNow();
    int64_t age = (int64_t) (now - pts);
    int64_t sound = soundDelay ? soundDelay() : -1;
    int64_t goal = sound < 0 ? INT64_MIN : std::min(sound - decodeNs - SCREEN_NS, MAX_HOLD_NS);
    if (!holding) {
        if (goal <= age) return;
        holding = true;
        lag = age;
        lagAt = now;
    }
    int64_t step = (int64_t) (now - lagAt) / 10;
    lagAt = now;
    if (goal > lag) lag = std::min(goal, lag + step);
    else lag = std::max(goal, lag - step);
    if (goal < age && lag <= age) { holding = false; return; }
    int64_t wait = std::min(lag - age, MAX_HOLD_NS * 2);
    if (wait <= 0) return;
    std::unique_lock<std::mutex> lock(queueMutex);
    queueWake.wait_for(lock, std::chrono::nanoseconds(wait), [this] { return !feeding; });
}

void VideoPlayer::decode(const uint8_t *d, size_t len, bool hevc, uint64_t ptsNs) {
    // UxPlay sets the first byte to 1 when a packet failed to decrypt.
    if (len < 5 || d[0] != 0) { lost++; return; }

    std::lock_guard<std::mutex> lock(mutex);
    if (!window) return;

    // Parameter sets come in front of a key frame, at the start and whenever the picture's format changes.
    std::vector<uint8_t> s, p, v;
    for (size_t at = 0; at + 4 < len;) {
        uint8_t h = d[at + 4];
        int type = hevc ? (h >> 1) & 0x3f : h & 0x1f;
        bool isVcl = hevc ? type < 32 : (type >= 1 && type <= 5);
        if (isVcl) break;
        size_t end = nextStart(d, len, at + 4);
        std::vector<uint8_t> nal(d + at, d + end);
        if (type == (hevc ? 33 : 7)) s = nal;
        else if (type == (hevc ? 34 : 8)) p = nal;
        else if (hevc && type == 32) v = nal;
        at = end;
    }
    if (!s.empty() && !p.empty() && (!codec || !running || s != sps || p != pps || v != vps)) {
        sps = s; pps = p; vps = v;
        closeLocked();
        if (!open(hevc)) { closeLocked(); return; }
    }
    if (!codec) return;

    // Block rather than drop: a missing frame corrupts everything up to the next key frame, and TCP
    // back-pressure tells the sender to slow down.
    ssize_t idx = -1;
    while (running && (idx = AMediaCodec_dequeueInputBuffer(codec, 20000)) == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {}
    if (!running || idx < 0) { lost++; return; }
    size_t cap = 0;
    uint8_t *buf = AMediaCodec_getInputBuffer(codec, idx, &cap);
    size_t n = len;
    if (!buf || cap < len) {
        LOGE("video frame of %zu bytes does not fit the decoder's %zu", len, cap);
        lost++;
        n = 0;
    } else {
        memcpy(buf, d, len);
    }
    AMediaCodec_queueInputBuffer(codec, idx, 0, n, ptsNs / 1000, 0);
    if (!fedAt) { fedPts = ptsNs / 1000; fedAt = clockNow(); }   // time one frame at a time through the decoder
}

bool VideoPlayer::open(bool hevc) {
    const char *mime = hevc ? "video/hevc" : "video/avc";
    codec = AMediaCodec_createDecoderByType(mime);
    if (!codec) { LOGE("no decoder for %s", mime); return false; }

    AMediaFormat *f = AMediaFormat_new();
    AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, mime);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, 1920);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, 1080);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, 2 * 1024 * 1024);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_PRIORITY, 0);
    if (hevc) {
        std::vector<uint8_t> all(vps);
        all.insert(all.end(), sps.begin(), sps.end());
        all.insert(all.end(), pps.begin(), pps.end());
        AMediaFormat_setBuffer(f, "csd-0", all.data(), all.size());
    } else {
        AMediaFormat_setBuffer(f, "csd-0", sps.data(), sps.size());
        AMediaFormat_setBuffer(f, "csd-1", pps.data(), pps.size());
    }
    media_status_t st = AMediaCodec_configure(codec, f, window, nullptr, 0);
    AMediaFormat_delete(f);
    if (st == AMEDIA_OK) st = AMediaCodec_start(codec);
    if (st != AMEDIA_OK) { LOGE("video decoder did not start: %d", st); return false; }

    LOGI("video decoder started (%s)", mime);
    running = true;
    output = std::thread(&VideoPlayer::drain, this, codec);
    return true;
}

void VideoPlayer::drain(AMediaCodec *c) {
    setpriority(PRIO_PROCESS, 0, -8);
    while (running) {
        AMediaCodecBufferInfo info;
        ssize_t idx = AMediaCodec_dequeueOutputBuffer(c, &info, 20000);
        if (idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER || idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) continue;
        if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) { reportSize(c); continue; }
        if (idx < 0) {
            LOGE("video decoder failed: %zd", idx);
            running = false;             // reopened at the next key frame
            break;
        }
        // Pictures pile up after a Wi-Fi hiccup: jump to the newest instead of staying behind.
        for (;;) {
            AMediaCodecBufferInfo ni;
            ssize_t next = AMediaCodec_dequeueOutputBuffer(c, &ni, 0);
            if (next == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) { reportSize(c); continue; }
            if (next < 0) break;
            AMediaCodec_releaseOutputBuffer(c, idx, false);
            skipped++;
            idx = next;
            info = ni;
        }
        AMediaCodec_releaseOutputBuffer(c, idx, true);
        if (uint64_t t = fedAt; t && (uint64_t) info.presentationTimeUs >= fedPts) {
            if ((uint64_t) info.presentationTimeUs == fedPts)
                decodeNs = decodeNs + ((int64_t) (clockNow() - t) - decodeNs) / 10;
            fedAt = 0;
        }
        int64_t late = (int64_t) (clockNow() / 1000) - info.presentationTimeUs;
        shown++;
        latencySumUs += late;
        if (late > latencyMaxUs) latencyMaxUs = (int) std::min<int64_t>(late, 1000000000);
    }
}

void VideoPlayer::reportSize(AMediaCodec *c) {
    AMediaFormat *f = AMediaCodec_getOutputFormat(c);
    int32_t w = 0, h = 0, l, t, r, b;
    AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_WIDTH, &w);
    AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_HEIGHT, &h);
    if (AMediaFormat_getRect(f, AMEDIAFORMAT_KEY_DISPLAY_CROP, &l, &t, &r, &b) && r > l && b > t) {
        w = r - l + 1;
        h = b - t + 1;
    }
    AMediaFormat_delete(f);
    LOGI("video is %dx%d", w, h);
    if (w > 0 && h > 0) emit(EV_VIDEO_SIZE, w, h);
}

void VideoPlayer::closeLocked() {
    running = false;
    if (output.joinable()) output.join();
    if (codec) {
        AMediaCodec_stop(codec);
        AMediaCodec_delete(codec);
        codec = nullptr;
    }
}

void VideoPlayer::stop() {
    std::lock_guard<std::mutex> life(lifecycle);
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        feeding = false;
        running = false;                 // releases a decode() waiting for an input buffer
        queue.clear();
        queueWake.notify_all();
    }
    if (feeder.joinable()) feeder.join();
    fedAt = 0;
    std::lock_guard<std::mutex> lock(mutex);
    closeLocked();
    sps.clear(); pps.clear(); vps.clear();
}

void VideoPlayer::logStats() {
    int n = shown.exchange(0), sk = skipped.exchange(0), lo = lost.exchange(0);
    int64_t sum = latencySumUs.exchange(0);
    int max = latencyMaxUs.exchange(0);
    if (n || sk || lo)
        LOGI("video: shown=%d skipped=%d lost=%d delay avg=%lldms max=%dms decode=%lldms", n, sk, lo,
             (long long) (n ? sum / n / 1000 : 0), max / 1000, (long long) (decodeNs / 1000000));
}
