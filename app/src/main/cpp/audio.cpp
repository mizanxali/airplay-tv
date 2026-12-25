#include "audio.h"
#include "common.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <media/NdkMediaFormat.h>

// AirPlay's compression types: 1 PCM, 2 ALAC, 4 AAC-LC, 8 AAC-ELD (what screen mirroring uses).
void AudioPlayer::submit(const uint8_t *d, size_t len, int ct, uint64_t ptsNs) {
    if (!len) return;
    std::lock_guard<std::mutex> lock(mutex);
    if (ct != format) {
        if (ct == refused) return;
        closeLocked();
        if (!open(ct)) {
            closeLocked();
            refused = ct;
            if (ct == 1 || ct == 2) emit(EV_AUDIO_ONLY);
            return;
        }
        format = ct;
        refused = -1;
    }
    packets++;
    ssize_t idx = -1;
    for (int tries = 0; tries < 10 && idx < 0; tries++) {
        idx = AMediaCodec_dequeueInputBuffer(codec, 5000);
        collect();
    }
    if (idx < 0) { dropped++; return; }
    size_t cap = 0;
    uint8_t *buf = AMediaCodec_getInputBuffer(codec, idx, &cap);
    size_t n = buf && len <= cap ? len : 0;
    if (n) memcpy(buf, d, n);
    AMediaCodec_queueInputBuffer(codec, idx, 0, n, ptsNs / 1000, 0);
    uint64_t now = clockNow();
    if (now - lastAt > 1500000000ull) { startedAt = now; heardAfter = -1; }
    lastAt = now;
    collect();
}

bool AudioPlayer::open(int ct) {
    static const uint8_t ELD[] = {0xF8, 0xE8, 0x50, 0x00}, LC[] = {0x12, 0x10};  // 44.1 kHz stereo
    if (ct != 4 && ct != 8) { LOGW("audio type %d is not supported", ct); return false; }

    codec = AMediaCodec_createDecoderByType("audio/mp4a-latm");
    if (!codec) { LOGE("no AAC decoder"); return false; }
    AMediaFormat *f = AMediaFormat_new();
    AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, "audio/mp4a-latm");
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_SAMPLE_RATE, RATE);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_CHANNEL_COUNT, CH);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_AAC_PROFILE, ct == 8 ? 39 : 2);
    AMediaFormat_setBuffer(f, "csd-0", ct == 8 ? ELD : LC, ct == 8 ? sizeof ELD : sizeof LC);
    media_status_t st = AMediaCodec_configure(codec, f, nullptr, nullptr, 0);
    AMediaFormat_delete(f);
    if (st == AMEDIA_OK) st = AMediaCodec_start(codec);
    if (st != AMEDIA_OK) { LOGE("audio decoder did not start: %d", st); return false; }

    // The normal mixer path, not the low-latency one, so the TV's own sound settings still apply.
    AAudioStreamBuilder *b = nullptr;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return false;
    AAudioStreamBuilder_setSampleRate(b, RATE);
    AAudioStreamBuilder_setChannelCount(b, CH);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_MEDIA);
    AAudioStreamBuilder_setContentType(b, AAUDIO_CONTENT_TYPE_MOVIE);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_NONE);
    AAudioStreamBuilder_setDataCallback(b, onAudio, this);
    aaudio_result_t r = AAudioStreamBuilder_openStream(b, &stream);
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK) { LOGE("audio output: %s", AAudio_convertResultToText(r)); stream = nullptr; return false; }
    wr = 0; rd = 0; priming = true; flushRequested = false;
    r = AAudioStream_requestStart(stream);
    if (r != AAUDIO_OK) { LOGE("audio start: %s", AAudio_convertResultToText(r)); return false; }
    LOGI("audio started (type %d), output buffer %d frames", ct, AAudioStream_getBufferSizeInFrames(stream));
    return true;
}

// Move decoded sound into the ring.
void AudioPlayer::collect() {
    AMediaCodecBufferInfo info;
    for (;;) {
        ssize_t idx = AMediaCodec_dequeueOutputBuffer(codec, &info, 0);
        if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat *f = AMediaCodec_getOutputFormat(codec);
            LOGI("audio format %s", AMediaFormat_toString(f));
            AMediaFormat_delete(f);
            continue;
        }
        if (idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) continue;
        if (idx < 0) return;
        size_t cap = 0;
        uint8_t *buf = AMediaCodec_getOutputBuffer(codec, idx, &cap);
        uint32_t frames = buf ? info.size / (CH * sizeof(int16_t)) : 0;
        uint32_t w = wr.load(std::memory_order_relaxed);
        uint32_t room = CAP - (w - rd.load(std::memory_order_acquire));
        if (frames > room) { dropped++; frames = 0; }
        const int16_t *pcm = reinterpret_cast<const int16_t *>(buf + info.offset);
        for (uint32_t done = 0; done < frames;) {
            uint32_t at = (w + done) & (CAP - 1), n = std::min(frames - done, CAP - at);
            memcpy(&ring[at * CH], pcm + done * CH, n * CH * sizeof(int16_t));
            done += n;
        }
        wr.store(w + frames, std::memory_order_release);
        if (frames && ++sinceMeasure >= 25)
            measure(info.presentationTimeUs * 1000ull + frames * 1000000000ull / RATE);
        AMediaCodec_releaseOutputBuffer(codec, idx, false);
    }
}

// The newest sample in the ring is heard once everything queued ahead of it has been played.
void AudioPlayer::measure(uint64_t endPtsNs) {
    int64_t pos = 0, at = 0;
    if (priming || AAudioStream_getTimestamp(stream, CLOCK_MONOTONIC, &pos, &at) != AAUDIO_OK) return;
    sinceMeasure = 0;
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t now = ts.tv_sec * 1000000000LL + ts.tv_nsec;
    int64_t pending = AAudioStream_getFramesWritten(stream) - (pos + (now - at) * RATE / 1000000000LL);
    int64_t ahead = (int64_t) (wr - rd) + std::max<int64_t>(pending, 0);
    int64_t d = (int64_t) clockNow() + ahead * 1000000000LL / RATE - (int64_t) endPtsNs;
    if (d < 0 || d > 1000000000LL) return;
    int64_t old = heardAfter;
    heardAfter = old < 0 ? d : old + (d - old) / 5;
}

int64_t AudioPlayer::delay() const {
    uint64_t now = clockNow();
    // Not for a short beep, and not once sound has stopped.
    if (now - lastAt > 1500000000ull || now - startedAt < 700000000ull) return -1;
    return heardAfter;
}

aaudio_data_callback_result_t AudioPlayer::onAudio(AAudioStream *, void *self, void *out, int32_t frames) {
    static_cast<AudioPlayer *>(self)->fill(static_cast<int16_t *>(out), (uint32_t) frames);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void AudioPlayer::fill(int16_t *out, uint32_t frames) {
    uint32_t r = rd.load(std::memory_order_relaxed), have = wr.load(std::memory_order_acquire) - r;
    if (flushRequested.exchange(false)) { r += have; have = 0; priming = true; }
    if (priming && have >= std::max(TARGET, frames)) priming = false;
    if (!priming && have > LIMIT + frames) {   // the sender's clock runs faster, or a burst arrived late
        r += have - TARGET - frames;
        have = TARGET + frames;
        catchups++;
    }
    uint32_t n = priming ? 0 : std::min(have, frames);
    float goal = gain.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < n; i++) {
        gainNow += (goal - gainNow) * 0.002f;  // no click when the volume moves
        const int16_t *s = &ring[((r + i) & (CAP - 1)) * CH];
        out[i * CH] = (int16_t) (s[0] * gainNow);
        out[i * CH + 1] = (int16_t) (s[1] * gainNow);
    }
    if (n < frames) {
        memset(out + n * CH, 0, (frames - n) * CH * sizeof(int16_t));
        if (!priming) { priming = true; underruns++; }
    }
    rd.store(r + n, std::memory_order_release);
}

void AudioPlayer::setVolume(float db) {   // 0 is full, -30 the lowest step, -144 mute
    gain = db <= -30.0f ? 0.0f : std::pow(10.0f, std::min(db, 0.0f) / 20.0f);
}

void AudioPlayer::closeLocked() {
    if (stream) {
        AAudioStream_requestStop(stream);
        AAudioStream_close(stream);
        stream = nullptr;
    }
    if (codec) {
        AMediaCodec_stop(codec);
        AMediaCodec_delete(codec);
        codec = nullptr;
    }
    format = -1;
}

void AudioPlayer::stop() {
    std::lock_guard<std::mutex> lock(mutex);
    closeLocked();
    refused = -1;
}

void AudioPlayer::logStats() {
    std::lock_guard<std::mutex> lock(mutex);
    int p = packets.exchange(0), u = underruns.exchange(0), c = catchups.exchange(0), d = dropped.exchange(0);
    if (!stream || !p) return;
    LOGI("audio: packets=%d underruns=%d catchups=%d dropped=%d queued=%ums delay=%lldms", p, u, c, d,
         (wr - rd) * 1000 / RATE, (long long) (heardAfter / 1000000));
}
