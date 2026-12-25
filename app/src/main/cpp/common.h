#pragma once
#include <android/log.h>
#include <cstdint>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "AirTV", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "AirTV", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "AirTV", __VA_ARGS__)

// Keep in step with Receiver.java.
enum Event {
    EV_READY = 1,          // listening and advertised
    EV_CLIENT = 2,         // text = the sender's name
    EV_VIDEO_SIZE = 3,     // a x b, first picture is coming
    EV_ENDED = 4,          // mirroring stopped
    EV_FAILED = 5,         // could not start; text = reason
    EV_AUDIO_ONLY = 6,     // music-only AirPlay, which is not supported
};
void emit(Event what, int a = 0, int b = 0, const char *text = nullptr);

// UxPlay's clock (nanoseconds), which its packet timestamps are converted to.
uint64_t clockNow();
