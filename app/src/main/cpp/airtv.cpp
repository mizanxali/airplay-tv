// Runs UxPlay's AirPlay server and hands its video and audio to the TV's decoders.
#include <jni.h>
#include <android/native_window_jni.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "raop.h"
#include "logger.h"
#include "audio.h"
#include "common.h"
#include "video.h"

namespace {

JavaVM *vm;
jclass receiverClass;
jmethodID onEvent;

VideoPlayer video;
AudioPlayer audio;
ANativeWindow *window;

std::thread server;
std::mutex mutex;
std::condition_variable wake;
bool running, restartHttpd, dropConnections;    // guarded by mutex
std::atomic<float> volumeDb{0.0f};

struct Config {
    std::string name, mac, keyFile;
    int width, height, fps;
    bool debug;
} config;

void request(bool &flag) {
    std::lock_guard<std::mutex> lock(mutex);
    flag = true;
    wake.notify_all();
}

void endSession() {
    video.stop();
    audio.stop();
    emit(EV_ENDED);
}

raop_callbacks_t callbacks() {
    raop_callbacks_t c{};
    c.video_process = [](void *, raop_ntp_t *, video_decode_struct *v) {
        video.submit(v->data, v->data_len, v->is_h265, v->ntp_time_local);
    };
    c.audio_process = [](void *, raop_ntp_t *, audio_decode_struct *a) {
        audio.submit(a->data, a->data_len, a->ct, a->ntp_time_local);
    };
    c.video_set_codec_and_size = [](void *, video_codec_t codec, unsigned short ws, unsigned short hs, unsigned short,
                                    unsigned short, unsigned short w, unsigned short h) {
        LOGI("sender's screen is %ux%u, sent as %ux%u, codec %d", ws, hs, w, h, codec);
        return 0;
    };
    c.video_reset = [](void *, reset_type_t type) {
        LOGI("video reset %d", type);
        endSession();
        if (type != RESET_TYPE_RTP_TO_HLS_TEARDOWN && type != RESET_TYPE_NOHOLD) request(dropConnections);
    };
    c.conn_reset = [](void *, int reason) {
        LOGW("connection lost (%d)", reason);
        endSession();
        request(restartHttpd);
    };
    c.conn_init = [](void *) { LOGI("connection opened"); };
    c.conn_destroy = [](void *) { LOGI("connection closed"); };
    c.conn_feedback = [](void *) {};
    c.audio_flush = [](void *) { audio.flush(); };
    c.audio_set_volume = [](void *, float db) { volumeDb = db; audio.setVolume(db); };
    c.audio_set_client_volume = [](void *) { return (double) volumeDb; };
    c.report_client_request = [](void *, char *, char *model, char *name, bool *admit) {
        LOGI("request from a %s", model ? model : "?");
        *admit = true;
        emit(EV_CLIENT, 0, 0, name);
    };
    c.video_pause = [](void *) {};
    c.video_resume = [](void *) {};
    // Playing a video URL on the TV is not advertised; these only have to exist in case something asks anyway.
    c.on_video_play = [](void *, const char *, const float) {};
    c.on_video_scrub = [](void *, const float) {};
    c.on_video_rate = [](void *, const float) {};
    c.on_video_stop = [](void *) {};
    c.on_video_acquire_playback_info = [](void *, playback_info_t *p) { memset(p, 0, sizeof *p); };
    c.on_video_playlist_remove = [](void *) { return 0.0f; };
    return c;
}

void onLog(void *, int level, const char *msg) {
    int prio = level <= LOGGER_ERR ? ANDROID_LOG_ERROR : level == LOGGER_WARNING ? ANDROID_LOG_WARN
             : level >= LOGGER_DEBUG ? ANDROID_LOG_DEBUG : ANDROID_LOG_INFO;
    __android_log_write(prio, "AirTV.uxplay", msg);
}

const char *serve(raop_t *&raop, dnssd_t *&dnssd) {
    raop_callbacks_t c = callbacks();
    raop = raop_init(&c);
    if (!raop) return "AirPlay server did not start";
    raop_set_log_callback(raop, onLog, nullptr);
    raop_set_log_level(raop, config.debug ? LOGGER_DEBUG : LOGGER_INFO);
    raop_set_plist(raop, "width", config.width);
    raop_set_plist(raop, "height", config.height);
    raop_set_plist(raop, "refreshRate", config.fps);
    raop_set_plist(raop, "maxFPS", config.fps);
    if (raop_init2(raop, 1, config.mac.c_str(), config.keyFile.c_str())) return "could not create the pairing key";

    unsigned short tcp[3] = {}, udp[3] = {}, port = 0;
    raop_set_tcp_ports(raop, tcp);
    raop_set_udp_ports(raop, udp);

    unsigned hw[6];
    char addr[6];
    if (sscanf(config.mac.c_str(), "%x:%x:%x:%x:%x:%x", hw, hw + 1, hw + 2, hw + 3, hw + 4, hw + 5) != 6)
        return "bad device ID";
    for (int i = 0; i < 6; i++) addr[i] = (char) hw[i];
    int err = 0;
    dnssd = dnssd_init(config.name.c_str(), (int) config.name.size(), addr, 6, 0, &err);
    if (!dnssd) return "could not prepare the network advert";
    raop_set_dnssd(raop, dnssd);

    // AirPlay's usual port, so that a sender's cached address from last time still works.
    port = 7000;
    if (raop_start_httpd(raop, &port) < 0) {
        port = 0;
        if (raop_start_httpd(raop, &port) < 0) return "could not open a network port";
    }
    raop_set_port(raop, port);
    if (dnssd_register_raop(dnssd, port) || dnssd_register_airplay(dnssd, port))
        return "could not advertise on the network";
    LOGI("listening on port %u as \"%s\"", port, config.name.c_str());
    emit(EV_READY);

    auto nextStats = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lock(mutex);
    while (running) {
        wake.wait_for(lock, std::chrono::seconds(1), [] { return !running || restartHttpd || dropConnections; });
        if (!running) break;
        bool restart = restartHttpd, drop = dropConnections;
        restartHttpd = dropConnections = false;
        lock.unlock();
        if (restart) {
            raop_stop_httpd(raop);
            port = raop_get_port(raop);
            if (raop_start_httpd(raop, &port) < 0) return "the AirPlay server could not restart";
            raop_set_port(raop, port);
        } else if (drop) {
            raop_remove_known_connections(raop);
        }
        if (std::chrono::steady_clock::now() >= nextStats) {
            nextStats = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            video.logStats();
            audio.logStats();
        }
        lock.lock();
    }
    return nullptr;
}

void serverThread() {
    raop_t *raop = nullptr;
    dnssd_t *dnssd = nullptr;
    const char *error = serve(raop, dnssd);
    if (error) { LOGE("%s", error); emit(EV_FAILED, 0, 0, error); }
    video.stop();                        // frees a network thread that is waiting for the decoder
    if (dnssd) dnssd_unregister(dnssd);
    if (raop) raop_destroy(raop);
    if (dnssd) dnssd_destroy(dnssd);
    video.stop();
    audio.stop();
    LOGI("stopped");
}

std::string str(JNIEnv *env, jstring s) {
    const char *c = env->GetStringUTFChars(s, nullptr);
    std::string r(c ? c : "");
    if (c) env->ReleaseStringUTFChars(s, c);
    return r;
}

}  // namespace

void emit(Event what, int a, int b, const char *text) {
    JNIEnv *env = nullptr;
    bool attached = false;
    if (vm->GetEnv((void **) &env, JNI_VERSION_1_6) == JNI_EDETACHED) {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
        attached = true;
    }
    // Bytes, not NewStringUTF: a device name may hold emoji, which JNI's modified UTF-8 rejects.
    jbyteArray t = nullptr;
    if (text) {
        jsize n = (jsize) strlen(text);
        t = env->NewByteArray(n);
        if (t) env->SetByteArrayRegion(t, 0, n, (const jbyte *) text);
    }
    env->CallStaticVoidMethod(receiverClass, onEvent, (jint) what, a, b, t);
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (t) env->DeleteLocalRef(t);
    if (attached) vm->DetachCurrentThread();
}

uint64_t clockNow() { return get_local_time(); }

extern "C" int airtv_gethostname(char *buf, size_t len) {
    // Unique per TV and stable, from the device ID.
    std::string id;
    for (char c : config.mac) if (c != ':') id += c;
    snprintf(buf, len, "airtv-%s", id.c_str());
    return 0;
}

extern "C" JNIEXPORT jint JNI_OnLoad(JavaVM *v, void *) {
    vm = v;
    JNIEnv *env = nullptr;
    if (v->GetEnv((void **) &env, JNI_VERSION_1_6) != JNI_OK) return JNI_ERR;
    jclass c = env->FindClass("io/github/mizanxali/airtv/Receiver");
    if (!c) return JNI_ERR;
    receiverClass = (jclass) env->NewGlobalRef(c);
    onEvent = env->GetStaticMethodID(c, "onEvent", "(III[B)V");
    if (!onEvent) return JNI_ERR;
    ntp_global_init();
    return JNI_VERSION_1_6;
}

extern "C" JNIEXPORT void JNICALL
Java_io_github_mizanxali_airtv_Receiver_nativeStart(JNIEnv *env, jclass, jobject surface, jstring name, jstring mac,
                                                    jstring keyFile, jint width, jint height, jint fps, jboolean debug) {
    if (server.joinable()) return;
    config = {str(env, name), str(env, mac), str(env, keyFile), width, height, fps, debug == JNI_TRUE};
    window = ANativeWindow_fromSurface(env, surface);
    video.setWindow(window);
    video.setSoundDelay([] { return audio.delay(); });
    running = true;
    restartHttpd = dropConnections = false;
    server = std::thread(serverThread);
}

extern "C" JNIEXPORT void JNICALL Java_io_github_mizanxali_airtv_Receiver_nativeStop(JNIEnv *, jclass) {
    if (!server.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(mutex);
        running = false;
        wake.notify_all();
    }
    server.join();
    video.setWindow(nullptr);
    if (window) ANativeWindow_release(window);
    window = nullptr;
}
