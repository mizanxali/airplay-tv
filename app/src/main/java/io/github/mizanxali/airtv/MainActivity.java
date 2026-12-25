package io.github.mizanxali.airtv;

import android.app.Activity;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.net.ConnectivityManager;
import android.net.wifi.WifiManager;
import android.os.Bundle;
import android.util.Log;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.io.File;
import java.security.SecureRandom;
import java.util.Locale;

/**
 * Receives AirPlay screen mirroring for as long as it is on screen. Leaving the app closes the server, so nothing
 * stays in memory or on the network behind other apps.
 */
public final class MainActivity extends Activity implements SurfaceHolder.Callback, Receiver.Listener {

    private FrameLayout root;
    private SurfaceView video;
    private LinearLayout panel;
    private TextView title, detail, hint;
    private WifiManager.MulticastLock multicast;
    private WifiManager.WifiLock wifi;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);
        video = new SurfaceView(this);
        root.addView(video, new FrameLayout.LayoutParams(-1, -1, Gravity.CENTER));

        panel = new LinearLayout(this);
        panel.setOrientation(LinearLayout.VERTICAL);
        panel.setGravity(Gravity.CENTER);
        panel.setBackgroundColor(0xFF10141C);
        ImageView icon = new ImageView(this);
        icon.setImageResource(R.drawable.icon);
        panel.addView(icon, new LinearLayout.LayoutParams(dp(96), dp(96)));
        title = text(32, Color.WHITE, 28);
        detail = text(20, 0xFFD5DAE3, 14);
        hint = text(16, 0xFF8E97A8, 28);
        root.addView(panel, new FrameLayout.LayoutParams(-1, -1));
        setContentView(root);

        WifiManager wm = (WifiManager) getApplicationContext().getSystemService(Context.WIFI_SERVICE);
        multicast = wm.createMulticastLock("airtv");
        wifi = wm.createWifiLock(WifiManager.WIFI_MODE_FULL_HIGH_PERF, "airtv");
        multicast.setReferenceCounted(false);
        wifi.setReferenceCounted(false);

        video.getHolder().addCallback(this);
    }

    private TextView text(int sp, int color, int topDp) {
        TextView t = new TextView(this);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP, sp);
        t.setTextColor(color);
        t.setGravity(Gravity.CENTER);
        t.setLineSpacing(0, 1.2f);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(-2, -2);
        lp.topMargin = dp(topDp);
        panel.addView(t, lp);
        return t;
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }

    private void show(String t, String d, String h) {
        title.setText(t);
        detail.setText(d);
        hint.setText(h);
        panel.setVisibility(View.VISIBLE);
    }

    private void showReady() {
        show(getString(R.string.ready), getString(R.string.how, getString(R.string.receiver_name)),
                getString(R.string.same_wifi));
    }

    // The surface lives exactly as long as the app is on screen, and so does the server.

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        ConnectivityManager cm = getSystemService(ConnectivityManager.class);
        if (cm.getActiveNetwork() == null) {
            show(getString(R.string.no_network), getString(R.string.no_network_how), "");
            return;
        }
        show(getString(R.string.starting), "", "");
        multicast.acquire();
        wifi.acquire();
        Receiver.start(this, holder.getSurface(), getString(R.string.receiver_name), deviceId(),
                new File(getFilesDir(), "pairing_key").getPath(), 1920, 1080, 60, Log.isLoggable("AirTV", Log.DEBUG));
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {}

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        Receiver.stop();
        if (multicast.isHeld()) multicast.release();
        if (wifi.isHeld()) wifi.release();
    }

    @Override
    public void onReceiverEvent(int what, int a, int b, String text) {
        switch (what) {
            case Receiver.READY:
            case Receiver.ENDED:
                showReady();
                break;
            case Receiver.CLIENT:
                if (panel.getVisibility() == View.VISIBLE)
                    show(getString(R.string.connecting, text == null || text.isEmpty() ? "…" : text), "", "");
                break;
            case Receiver.VIDEO_SIZE:
                fit(a, b);
                panel.setVisibility(View.GONE);
                break;
            case Receiver.AUDIO_ONLY:
                if (panel.getVisibility() == View.VISIBLE)
                    show(getString(R.string.ready), getString(R.string.music_only), "");
                break;
            case Receiver.FAILED:
                show(getString(R.string.failed), text, "");
                break;
            default:
        }
    }

    /** Largest size with the picture's own shape: black bars rather than stretching. */
    private void fit(int w, int h) {
        int rw = root.getWidth(), rh = root.getHeight();
        if (rw == 0 || rh == 0) return;
        float scale = Math.min((float) rw / w, (float) rh / h);
        FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) video.getLayoutParams();
        lp.width = Math.min(rw, Math.round(w * scale));
        lp.height = Math.min(rh, Math.round(h * scale));
        video.setLayoutParams(lp);
    }

    /** A made-up, locally administered MAC address: Android doesn't give apps the real one. Kept between starts. */
    private String deviceId() {
        SharedPreferences p = getPreferences(MODE_PRIVATE);
        String id = p.getString("device_id", null);
        if (id == null) {
            byte[] r = new byte[6];
            new SecureRandom().nextBytes(r);
            r[0] = (byte) ((r[0] & 0xFC) | 0x02);
            id = String.format(Locale.ROOT, "%02X:%02X:%02X:%02X:%02X:%02X", r[0], r[1], r[2], r[3], r[4], r[5]);
            p.edit().putString("device_id", id).apply();
        }
        return id;
    }
}
