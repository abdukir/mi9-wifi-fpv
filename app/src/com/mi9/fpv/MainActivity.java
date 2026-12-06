package com.mi9.fpv;

import android.app.Activity;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLExt;
import android.opengl.EGLSurface;
import android.opengl.GLES20;
import android.opengl.GLSurfaceView;
import android.os.Bundle;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

import java.io.BufferedInputStream;
import java.io.DataInputStream;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

import javax.microedition.khronos.egl.EGL10;
import javax.microedition.khronos.opengles.GL10;

// Shows the pictures fpvrx (the root receiver on the Wi-Fi chip) serves on 127.0.0.1:5800.
// Protocol (little endian): "FPV1" w h seq + w*h RGBA (w 0 = no signal) | "FPV2" w h seq y0 y1 + rows y0..y1 |
// "FPVS" len 0 0 + status text. To fpvrx: "TUNE <MHz>\n" (retune; it remembers the channel).
// Tap the picture: show/hide the status line and the buttons. CH: channel picker. REC: DVR (Movies/Mi9FPV).
//
// Lowest latency: OpenGL with swap interval 0, so the buffer queue keeps only the newest picture and the
// display takes it at its next refresh (a Canvas SurfaceView queued every strip: ~40 ms in the queue). Each strip
// uploads only its rows to the texture. The DVR draws each finished field from the same texture into the
// hardware encoder's surface.
public class MainActivity extends Activity implements Runnable, GLSurfaceView.Renderer {
    // ---- channels (MHz). Bands as on common VTX / receiver tables.
    static final String[] BANDS = {"A", "B", "E", "F", "R", "L"};
    static final int[][] FREQ = {
            {5865, 5845, 5825, 5805, 5785, 5765, 5745, 5725},
            {5733, 5752, 5771, 5790, 5809, 5828, 5847, 5866},
            {5705, 5685, 5665, 5645, 5885, 5905, 5925, 5945},
            {5740, 5760, 5780, 5800, 5820, 5840, 5860, 5880},
            {5658, 5695, 5732, 5769, 5806, 5843, 5880, 5917},
            {5362, 5399, 5436, 5473, 5510, 5547, 5584, 5621}};

    // The chip tunes to Wi-Fi channel centres only (country GB: 5180-5320, 5500-5720, 5745-5865); the rest is
    // a digital shift within its +-10.8 MHz passband. Same table as fpvrx's pick_centre().
    static int offset(int mhz) {
        int[] lo = {5180, 5500, 5745}, hi = {5320, 5720, 5865};
        int best = 5745;
        for (int b = 0; b < 3; b++)
            for (int c = lo[b]; c <= hi[b]; c += 20)
                if (Math.abs(mhz - c) < Math.abs(mhz - best)) best = c;
        return mhz - best;
    }
    static int quality(int mhz) {  // 2 good, 1 marginal, 0 out of reach
        int o = Math.abs(offset(mhz));
        return o <= 6 ? 2 : o <= 8 ? 1 : 0;
    }
    static String chName(int mhz) {
        for (int b = 0; b < BANDS.length; b++)
            for (int c = 0; c < 8; c++)
                if (FREQ[b][c] == mhz) return BANDS[b] + (c + 1);
        return "";
    }

    private GLSurfaceView view;
    private TextView text;
    private Button chBtn, recBtn;
    private LinearLayout controls;
    private FrameLayout picker;
    private final Button[][] chButtons = new Button[BANDS.length][8];
    private volatile boolean running;
    private volatile boolean overlay = true;
    private Thread thread;
    private final ExecutorService cmdExec = Executors.newSingleThreadExecutor();
    private volatile OutputStream cmdOut;

    // the picture, shared between the network thread and the renderer (lock: this)
    private int fw = 0, fh = 0;
    private ByteBuffer px;              // fw*fh*4, direct
    private int dirty0 = Integer.MAX_VALUE, dirty1 = 0;
    private boolean sizeChanged = false, noSignal = true;
    private long fieldsDone = 0, fieldNs = 0;  // fields completed (a strip reached the bottom row)

    // renderer state (GL thread only)
    private int tex = 0, prog = 0, texW = 0, texH = 0, vw = 1, vh = 1;
    private FloatBuffer quad;
    private EGLSurface encSurface = EGL14.EGL_NO_SURFACE;
    private Recorder encFor = null;
    private long encodedField = -1;

    // DVR (UI thread starts/stops; GL thread draws)
    private volatile Recorder rec;
    private volatile Recorder recStopping;

    private volatile String status = "";
    private volatile String fps = "";
    private volatile int curMhz = 0;
    private int failures = 0;
    private boolean startTried = false;
    private volatile String startMsg = "";
    private static final Pattern FREQ_RE = Pattern.compile("^(\\d{4}) MHz");

    // ------------------------------------------------------------------ UI
    private static GradientDrawable bg(int color) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(color);
        d.setCornerRadius(18);
        return d;
    }
    private Button button(String label, int color, float size) {
        Button b = new Button(this);
        b.setText(label);
        b.setAllCaps(false);
        b.setTextColor(Color.WHITE);
        b.setTextSize(size);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setBackground(bg(color));
        b.setPadding(8, 4, 8, 4);
        b.setMinWidth(0);
        b.setMinHeight(0);
        b.setMinimumWidth(0);
        b.setMinimumHeight(0);
        return b;
    }

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON | WindowManager.LayoutParams.FLAG_FULLSCREEN);
        view = new GLSurfaceView(this);
        view.setEGLContextClientVersion(2);
        view.setEGLConfigChooser(this::chooseConfig);
        view.setRenderer(this);
        view.setRenderMode(GLSurfaceView.RENDERMODE_WHEN_DIRTY);
        text = new TextView(this);
        text.setTextColor(Color.YELLOW);
        text.setTextSize(13);
        text.setShadowLayer(3, 1, 1, Color.BLACK);
        text.setPadding(24, 12, 24, 12);

        // buttons on the right
        controls = new LinearLayout(this);
        controls.setOrientation(LinearLayout.VERTICAL);
        controls.setGravity(Gravity.CENTER);
        chBtn = button("CH", 0xcc303a46, 15);
        recBtn = button("REC", 0xcc303a46, 15);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(260, 150);
        lp.setMargins(0, 16, 0, 16);
        controls.addView(chBtn, lp);
        controls.addView(recBtn, new LinearLayout.LayoutParams(lp));
        Button wifiBtn = button("Wi-Fi", 0xcc1f3b57, 15);
        controls.addView(wifiBtn, new LinearLayout.LayoutParams(lp));
        chBtn.setOnClickListener(v -> { refreshPicker(); picker.setVisibility(View.VISIBLE); });
        recBtn.setOnClickListener(v -> toggleRec());
        wifiBtn.setOnClickListener(v -> backToWifi());

        // channel picker
        picker = new FrameLayout(this);
        picker.setBackgroundColor(0xe0101418);
        picker.setVisibility(View.GONE);
        picker.setOnTouchListener((v, e) -> true);
        LinearLayout grid = new LinearLayout(this);
        grid.setOrientation(LinearLayout.VERTICAL);
        grid.setPadding(40, 24, 40, 24);
        for (int bi = 0; bi < BANDS.length; bi++) {
            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            TextView l = new TextView(this);
            l.setText(BANDS[bi]);
            l.setTextColor(Color.WHITE);
            l.setTextSize(20);
            l.setTypeface(Typeface.DEFAULT_BOLD);
            l.setGravity(Gravity.CENTER);
            row.addView(l, new LinearLayout.LayoutParams(80, -1));
            for (int ci = 0; ci < 8; ci++) {
                final int mhz = FREQ[bi][ci];
                Button cb = button(BANDS[bi] + (ci + 1) + "\n" + mhz, 0xff444444, 13);
                cb.setOnClickListener(v -> tune(mhz));
                LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(0, -1, 1);
                clp.setMargins(6, 6, 6, 6);
                row.addView(cb, clp);
                chButtons[bi][ci] = cb;
            }
            grid.addView(row, new LinearLayout.LayoutParams(-1, 0, 1));
        }
        LinearLayout bottom = new LinearLayout(this);
        bottom.setOrientation(LinearLayout.HORIZONTAL);
        bottom.setGravity(Gravity.CENTER_VERTICAL);
        TextView legend = new TextView(this);
        legend.setText("  green: on the chip's channel grid (within 6 MHz of a Wi-Fi channel centre)   amber: 7-8 MHz, edge of the band   grey: out of reach");
        legend.setTextColor(0xffbbbbbb);
        legend.setTextSize(12);
        bottom.addView(legend, new LinearLayout.LayoutParams(0, -2, 1));
        Button close = button("Close", 0xff5a3030, 15);
        close.setOnClickListener(v -> picker.setVisibility(View.GONE));
        bottom.addView(close, new LinearLayout.LayoutParams(220, 110));
        grid.addView(bottom, new LinearLayout.LayoutParams(-1, -2));
        picker.addView(grid, new FrameLayout.LayoutParams(-1, -1));

        FrameLayout root = new FrameLayout(this);
        root.addView(view, new FrameLayout.LayoutParams(-1, -1));
        root.addView(text, new FrameLayout.LayoutParams(-1, -2, Gravity.TOP));
        FrameLayout.LayoutParams cp = new FrameLayout.LayoutParams(-2, -2, Gravity.END | Gravity.CENTER_VERTICAL);
        cp.setMargins(0, 0, 36, 0);
        root.addView(controls, cp);
        root.addView(picker, new FrameLayout.LayoutParams(-1, -1));
        root.setOnTouchListener((v, e) -> {
            if (e.getAction() == MotionEvent.ACTION_DOWN) {
                overlay = !overlay;
                controls.setVisibility(overlay || rec != null ? View.VISIBLE : View.GONE);
                showText();
            }
            return true;
        });
        setContentView(root);
    }

    private void refreshPicker() {
        int cur = curMhz;
        for (int bi = 0; bi < BANDS.length; bi++)
            for (int ci = 0; ci < 8; ci++) {
                int mhz = FREQ[bi][ci], q = quality(mhz);
                int col = q == 2 ? 0xff2e7d32 : q == 1 ? 0xffa86b00 : 0xff3a3a3a;
                GradientDrawable d = bg(col);
                if (mhz == cur) d.setStroke(8, Color.WHITE);
                chButtons[bi][ci].setBackground(d);
                chButtons[bi][ci].setTextColor(q == 0 ? 0xff888888 : Color.WHITE);
            }
    }

    private void tune(int mhz) {
        picker.setVisibility(View.GONE);
        OutputStream o = cmdOut;
        if (o == null) { Toast.makeText(this, "receiver not connected", Toast.LENGTH_SHORT).show(); return; }
        if (quality(mhz) == 0)
            Toast.makeText(this, mhz + " MHz is " + Math.abs(offset(mhz)) + " MHz from the nearest Wi-Fi channel: probably no picture", Toast.LENGTH_LONG).show();
        cmdExec.execute(() -> {
            try { o.write(("TUNE " + mhz + "\n").getBytes("UTF-8")); o.flush(); } catch (Exception ignored) { }
        });
        curMhz = mhz;
        updateButtons();
    }

    private void updateButtons() {
        runOnUiThread(() -> {
            int m = curMhz;
            String n = chName(m);
            chBtn.setText(m == 0 ? "CH" : (n.isEmpty() ? "" : n + "\n") + m);
            Recorder r = rec;
            if (r != null) {
                long s = r.seconds();
                recBtn.setText(String.format("● %d:%02d\n%d MB", s / 60, s % 60, r.megabytes()));
                recBtn.setBackground(bg(0xddc62828));
            } else {
                recBtn.setText("REC");
                recBtn.setBackground(bg(0xcc303a46));
            }
        });
    }

    private void toggleRec() {
        if (rec != null) { stopRec(); return; }
        int w, h;
        synchronized (this) { w = fw; h = fh; }
        if (w == 0 || noSignal) { Toast.makeText(this, "no picture to record", Toast.LENGTH_SHORT).show(); return; }
        try {
            rec = new Recorder(this, w & ~15, h & ~15, 60);
            Toast.makeText(this, "recording to Movies/Mi9FPV/" + rec.name, Toast.LENGTH_SHORT).show();
        } catch (Exception e) {
            rec = null;
            Toast.makeText(this, "DVR: " + e.getMessage(), Toast.LENGTH_LONG).show();
        }
        updateButtons();
    }

    private void stopRec() {
        final Recorder r = rec;
        if (r == null) return;
        rec = null;
        recStopping = r;
        view.requestRender();  // the GL thread lets go of the encoder surface, then finish() runs
        updateButtons();
    }

    // Normal Wi-Fi back: stop our own connection first (it would start the receiver again), then wifi.sh stops the
    // receiver and leaves monitor mode. Opening the app again sets the chip up for FPV (~30 s).
    private void backToWifi() {
        if (rec != null) stopRec();
        running = false;
        text.setText("stopping the receiver, Wi-Fi coming back ...");
        new Thread(() -> {
            try { if (thread != null) thread.join(2000); } catch (InterruptedException ignored) { }
            String msg = "Wi-Fi is back on. Open Mi9 FPV again for video (~30 s setup).";
            try {
                Process p = Runtime.getRuntime().exec(new String[]{"su", "-c", "sh /data/local/tmp/wifi.sh"});
                if (p.waitFor() != 0) msg = "could not switch back: run tools/fpv wifi from the PC";
            } catch (Exception e) {
                msg = "no root for this app: run tools/fpv wifi from the PC";
            }
            final String m = msg;
            runOnUiThread(() -> { Toast.makeText(this, m, Toast.LENGTH_LONG).show(); finishAndRemoveTask(); });
        }, "wifi").start();
    }

    @Override
    protected void onResume() {
        super.onResume();
        getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN);
        view.onResume();
        running = true;
        startTried = false;
        failures = 0;
        startMsg = "";
        thread = new Thread(this, "fpv");
        thread.setPriority(Thread.MAX_PRIORITY);
        thread.start();
    }

    @Override
    protected void onPause() {
        if (rec != null) stopRec();
        running = false;
        try { if (thread != null) thread.join(1500); } catch (InterruptedException ignored) { }
        view.queueEvent(this::releaseEncoderSurface);
        view.onPause();
        super.onPause();
    }

    private long lastText = 0;
    private void showText() {
        final String s;
        if (noSignal) s = startMsg.isEmpty() ? (status.isEmpty() ? "waiting for fpvrx on 127.0.0.1:5800 ..." : "NO SIGNAL  |  " + status) : startMsg;
        else s = overlay ? fps + "  |  " + status : "";
        runOnUiThread(() -> text.setText(s));
    }
    private void maybeText() {
        long t = System.nanoTime();
        if (t - lastText > 250_000_000L) {
            lastText = t;
            showText();
            Matcher m = FREQ_RE.matcher(status);
            int f = m.find() ? Integer.parseInt(m.group(1)) : 0;
            if (f != 0) curMhz = f;
            updateButtons();
        }
    }

    private static int le(byte[] b, int o) {
        return (b[o] & 0xff) | (b[o + 1] & 0xff) << 8 | (b[o + 2] & 0xff) << 16 | (b[o + 3] & 0xff) << 24;
    }

    // ------------------------------------------------------------------ network thread
    @Override public void run() {
        byte[] hd = new byte[16], ext = new byte[8], row = null;
        while (running) {
            try (Socket s = new Socket()) {
                s.connect(new InetSocketAddress("127.0.0.1", 5800), 1000);
                failures = 0;
                startMsg = "";
                s.setTcpNoDelay(true);
                s.setReceiveBufferSize(4 << 20);
                cmdOut = s.getOutputStream();
                DataInputStream in = new DataInputStream(new BufferedInputStream(s.getInputStream(), 1 << 20));
                long t0 = System.nanoTime();
                int nf = 0, lastSeq = -1;
                while (running) {
                    in.readFully(hd);
                    int magic = le(hd, 0);
                    if (magic == 0x53565046) {  // FPVS
                        int n = le(hd, 4);
                        if (n < 0 || n > 4096) throw new Exception("bad status");
                        byte[] t = new byte[n];
                        in.readFully(t);
                        status = new String(t, "UTF-8");
                        maybeText();
                        continue;
                    }
                    if (magic != 0x31565046 && magic != 0x32565046) throw new Exception("bad stream");
                    int w = le(hd, 4), h = le(hd, 8), seq = le(hd, 12);
                    if (w <= 0 || h <= 0) {
                        synchronized (this) { noSignal = true; }
                        view.requestRender();
                        maybeText();
                        continue;
                    }
                    int y0 = 0, y1 = h;
                    if (magic == 0x32565046) {
                        in.readFully(ext);
                        y0 = le(ext, 0);
                        y1 = le(ext, 4);
                        if (y0 < 0 || y1 > h || y0 >= y1) throw new Exception("bad strip");
                    }
                    int n = (y1 - y0) * w * 4;
                    if (row == null || row.length < n) row = new byte[Math.max(n, w * h * 4)];
                    in.readFully(row, 0, n);
                    synchronized (this) {
                        if (px == null || fw != w || fh != h) {
                            px = ByteBuffer.allocateDirect(w * h * 4).order(ByteOrder.nativeOrder());
                            fw = w; fh = h; sizeChanged = true;
                            dirty0 = 0; dirty1 = h;
                        }
                        px.position(y0 * w * 4);
                        px.put(row, 0, n);
                        px.position(0);
                        dirty0 = Math.min(dirty0, y0);
                        dirty1 = Math.max(dirty1, y1);
                        noSignal = false;
                        if (y1 == h) { fieldsDone++; fieldNs = System.nanoTime(); }
                    }
                    view.requestRender();
                    if (lastSeq != -1 && seq - lastSeq > 0 && seq - lastSeq < 10) nf += seq - lastSeq;
                    lastSeq = seq;
                    long t = System.nanoTime();
                    if (t - t0 > 1000000000L) {
                        fps = String.format("%d x %d  %.1f fields/s", w, h, nf * 1e9 / (t - t0));
                        t0 = t;
                        nf = 0;
                    }
                    maybeText();
                }
            } catch (Exception e) {
                cmdOut = null;
                failures++;
                if (failures == 3 && !startTried) {
                    // nothing serves: start the receiver ourselves (this app has root in KernelSU)
                    startTried = true;
                    try {
                        Runtime.getRuntime().exec(new String[]{"su", "-c", "sh /data/local/tmp/fpvstart.sh"});
                        startMsg = "starting the receiver (first start sets the chip up: ~30 s) ...";
                    } catch (Exception x) {
                        startMsg = "no root for this app: grant it in KernelSU, or run tools/fpv start";
                    }
                }
                synchronized (this) { noSignal = true; }
                view.requestRender();
                showText();
                try { Thread.sleep(500); } catch (InterruptedException ignored) { }
            }
        }
        cmdOut = null;
    }

    // ------------------------------------------------------------------ renderer (GL thread)
    // An RGB888 config usable both for the screen and for the encoder's surface (EGL_RECORDABLE_ANDROID).
    private javax.microedition.khronos.egl.EGLConfig chooseConfig(EGL10 egl, javax.microedition.khronos.egl.EGLDisplay d) {
        int[] attr = {EGL10.EGL_RED_SIZE, 8, EGL10.EGL_GREEN_SIZE, 8, EGL10.EGL_BLUE_SIZE, 8,
                EGL10.EGL_RENDERABLE_TYPE, 4 /* EGL_OPENGL_ES2_BIT */, 0x3142 /* EGL_RECORDABLE_ANDROID */, 1, EGL10.EGL_NONE};
        javax.microedition.khronos.egl.EGLConfig[] c = new javax.microedition.khronos.egl.EGLConfig[1];
        int[] n = new int[1];
        if (egl.eglChooseConfig(d, attr, c, 1, n) && n[0] > 0) return c[0];
        int[] plain = {EGL10.EGL_RED_SIZE, 8, EGL10.EGL_GREEN_SIZE, 8, EGL10.EGL_BLUE_SIZE, 8,
                EGL10.EGL_RENDERABLE_TYPE, 4, EGL10.EGL_NONE};
        egl.eglChooseConfig(d, plain, c, 1, n);
        return c[0];
    }

    private static int shader(int type, String src) {
        int s = GLES20.glCreateShader(type);
        GLES20.glShaderSource(s, src);
        GLES20.glCompileShader(s);
        return s;
    }

    @Override public void onSurfaceCreated(GL10 gl, javax.microedition.khronos.egl.EGLConfig config) {
        // swap interval 0: eglSwapBuffers does not wait, the queue keeps only the newest picture
        EGL14.eglSwapInterval(EGL14.eglGetCurrentDisplay(), 0);
        prog = GLES20.glCreateProgram();
        GLES20.glAttachShader(prog, shader(GLES20.GL_VERTEX_SHADER,
                "attribute vec2 p; attribute vec2 t; varying vec2 v; void main(){ gl_Position = vec4(p, 0.0, 1.0); v = t; }"));
        GLES20.glAttachShader(prog, shader(GLES20.GL_FRAGMENT_SHADER,
                "precision mediump float; varying vec2 v; uniform sampler2D s; void main(){ gl_FragColor = texture2D(s, v); }"));
        GLES20.glLinkProgram(prog);
        float[] q = {-1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};  // x y u v (v flipped: row 0 at the top)
        quad = ByteBuffer.allocateDirect(q.length * 4).order(ByteOrder.nativeOrder()).asFloatBuffer();
        quad.put(q).position(0);
        int[] t = new int[1];
        GLES20.glGenTextures(1, t, 0);
        tex = t[0];
        GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, tex);
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_LINEAR);
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_LINEAR);
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_WRAP_S, GLES20.GL_CLAMP_TO_EDGE);
        GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_WRAP_T, GLES20.GL_CLAMP_TO_EDGE);
        GLES20.glPixelStorei(GLES20.GL_UNPACK_ALIGNMENT, 4);
        texW = texH = 0;
        encSurface = EGL14.EGL_NO_SURFACE;  // a new context: any old encoder surface went with the old one
        encFor = null;
        synchronized (this) { sizeChanged = true; dirty0 = 0; dirty1 = fh; }
    }

    @Override public void onSurfaceChanged(GL10 gl, int w, int h) { vw = w; vh = h; }

    private void drawQuad() {
        GLES20.glUseProgram(prog);
        int pa = GLES20.glGetAttribLocation(prog, "p"), ta = GLES20.glGetAttribLocation(prog, "t");
        quad.position(0);
        GLES20.glVertexAttribPointer(pa, 2, GLES20.GL_FLOAT, false, 16, quad);
        GLES20.glEnableVertexAttribArray(pa);
        quad.position(2);
        GLES20.glVertexAttribPointer(ta, 2, GLES20.GL_FLOAT, false, 16, quad);
        GLES20.glEnableVertexAttribArray(ta);
        GLES20.glActiveTexture(GLES20.GL_TEXTURE0);
        GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, tex);
        GLES20.glUniform1i(GLES20.glGetUniformLocation(prog, "s"), 0);
        GLES20.glDrawArrays(GLES20.GL_TRIANGLE_STRIP, 0, 4);
    }

    private void releaseEncoderSurface() {
        if (encSurface != EGL14.EGL_NO_SURFACE) {
            EGL14.eglDestroySurface(EGL14.eglGetCurrentDisplay(), encSurface);
            encSurface = EGL14.EGL_NO_SURFACE;
        }
        encFor = null;
        Recorder r = recStopping;
        if (r != null) {
            recStopping = null;
            new Thread(() -> {
                r.finish();
                runOnUiThread(() -> Toast.makeText(this, "saved Movies/Mi9FPV/" + r.name, Toast.LENGTH_SHORT).show());
            }, "dvr-finish").start();
        }
    }

    // draw the current picture into the encoder's surface (GL thread)
    private void encodeField(Recorder r, long ptsNs) {
        EGLDisplay dpy = EGL14.eglGetCurrentDisplay();
        EGLContext ctx = EGL14.eglGetCurrentContext();
        EGLSurface draw = EGL14.eglGetCurrentSurface(EGL14.EGL_DRAW), read = EGL14.eglGetCurrentSurface(EGL14.EGL_READ);
        if (encFor != r) {
            if (encSurface != EGL14.EGL_NO_SURFACE) EGL14.eglDestroySurface(dpy, encSurface);
            int[] id = new int[1];
            EGL14.eglQueryContext(dpy, ctx, EGL14.EGL_CONFIG_ID, id, 0);
            EGLConfig[] cfg = new EGLConfig[1];
            int[] n = new int[1];
            EGL14.eglChooseConfig(dpy, new int[]{EGL14.EGL_CONFIG_ID, id[0], EGL14.EGL_NONE}, 0, cfg, 0, 1, n, 0);
            encSurface = EGL14.eglCreateWindowSurface(dpy, cfg[0], r.input, new int[]{EGL14.EGL_NONE}, 0);
            encFor = r;
            if (encSurface == EGL14.EGL_NO_SURFACE) return;
        }
        if (encSurface == EGL14.EGL_NO_SURFACE) return;
        if (!EGL14.eglMakeCurrent(dpy, encSurface, encSurface, ctx)) return;
        GLES20.glViewport(0, 0, r.width, r.height);
        drawQuad();
        EGLExt.eglPresentationTimeANDROID(dpy, encSurface, ptsNs);
        EGL14.eglSwapBuffers(dpy, encSurface);
        EGL14.eglMakeCurrent(dpy, draw, read, ctx);
    }

    @Override public void onDrawFrame(GL10 gl) {
        boolean show;
        long fields, fNs;
        synchronized (this) {
            show = !noSignal && px != null;
            fields = fieldsDone;
            fNs = fieldNs;
            if (px != null) {
                if (sizeChanged || texW != fw || texH != fh) {
                    GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, tex);
                    px.position(0);
                    GLES20.glTexImage2D(GLES20.GL_TEXTURE_2D, 0, GLES20.GL_RGBA, fw, fh, 0, GLES20.GL_RGBA, GLES20.GL_UNSIGNED_BYTE, px);
                    texW = fw; texH = fh; sizeChanged = false;
                } else if (dirty1 > dirty0) {
                    GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, tex);
                    px.position(dirty0 * fw * 4);
                    GLES20.glTexSubImage2D(GLES20.GL_TEXTURE_2D, 0, 0, dirty0, fw, dirty1 - dirty0, GLES20.GL_RGBA, GLES20.GL_UNSIGNED_BYTE, px);
                }
                px.position(0);
                dirty0 = Integer.MAX_VALUE;
                dirty1 = 0;
            }
        }
        GLES20.glViewport(0, 0, vw, vh);
        GLES20.glClearColor(0, 0, 0, 1);
        GLES20.glClear(GLES20.GL_COLOR_BUFFER_BIT);
        if (show && texW != 0) {
            // 4:3, as large as fits
            int w = vw, h = vw * 3 / 4;
            if (h > vh) { h = vh; w = vh * 4 / 3; }
            GLES20.glViewport((vw - w) / 2, (vh - h) / 2, w, h);
            drawQuad();
        }
        // DVR: once per finished field, after the screen's draw (the screen comes first)
        if (recStopping != null) releaseEncoderSurface();
        Recorder r = rec;
        if (r != null && show && texW != 0 && fields != encodedField) {
            encodedField = fields;
            encodeField(r, fNs);
        }
    }
}
