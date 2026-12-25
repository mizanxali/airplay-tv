package io.github.mizanxali.airtv;

import android.os.Handler;
import android.os.Looper;
import android.view.Surface;

import java.nio.charset.StandardCharsets;

/** The native AirPlay server. Events arrive on the main thread. */
final class Receiver {

    // Keep in step with common.h.
    static final int READY = 1, CLIENT = 2, VIDEO_SIZE = 3, ENDED = 4, FAILED = 5, AUDIO_ONLY = 6;

    interface Listener {
        void onReceiverEvent(int what, int a, int b, String text);
    }

    static {
        System.loadLibrary("airtv");
    }

    private static final Handler MAIN = new Handler(Looper.getMainLooper());
    private static Listener listener;   // main thread only

    private Receiver() {}

    static void start(Listener l, Surface surface, String name, String mac, String keyFile, int width, int height,
                      int fps, boolean debug) {
        listener = l;
        nativeStart(surface, name, mac, keyFile, width, height, fps, debug);
    }

    /** Returns once nothing draws on the surface any more. */
    static void stop() {
        listener = null;
        nativeStop();
    }

    @SuppressWarnings("unused")   // called from airtv.cpp, on its own threads
    static void onEvent(int what, int a, int b, byte[] text) {
        String s = text == null ? null : new String(text, StandardCharsets.UTF_8);
        MAIN.post(() -> {
            if (listener != null) listener.onReceiverEvent(what, a, b, s);
        });
    }

    private static native void nativeStart(Surface surface, String name, String mac, String keyFile, int width,
                                           int height, int fps, boolean debug);

    private static native void nativeStop();
}
