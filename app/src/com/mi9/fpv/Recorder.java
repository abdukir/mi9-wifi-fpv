package com.mi9.fpv;

import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaFormat;
import android.media.MediaMuxer;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.MediaStore;
import android.view.Surface;

import java.nio.ByteBuffer;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

// DVR: H.264 in MP4 through the hardware encoder. The renderer draws each finished field into the encoder's
// input surface (same GL texture as the screen, so recording costs one extra small draw, no copies on the CPU).
// Files go to Movies/Mi9FPV (MediaStore: visible in the gallery, no storage permission needed).
final class Recorder {
    final int width, height;
    final Surface input;
    final String name;
    private final MediaCodec codec;
    private final MediaMuxer muxer;
    private final ParcelFileDescriptor pfd;
    private final ContentResolver resolver;
    private final Uri uri;
    private final Thread drain;
    private int track = -1;
    private volatile boolean muxing = false;
    final long startNs = System.nanoTime();
    private volatile long bytes = 0;

    Recorder(Context ctx, int w, int h, int fps) throws Exception {
        width = w;
        height = h;
        name = "FPV_" + new SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(new Date()) + ".mp4";
        resolver = ctx.getContentResolver();
        ContentValues cv = new ContentValues();
        cv.put(MediaStore.Video.Media.DISPLAY_NAME, name);
        cv.put(MediaStore.Video.Media.MIME_TYPE, "video/mp4");
        cv.put(MediaStore.Video.Media.RELATIVE_PATH, "Movies/Mi9FPV");
        cv.put(MediaStore.Video.Media.IS_PENDING, 1);
        uri = resolver.insert(MediaStore.Video.Media.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY), cv);
        if (uri == null) throw new Exception("MediaStore insert failed");
        pfd = resolver.openFileDescriptor(uri, "rw");
        muxer = new MediaMuxer(pfd.getFileDescriptor(), MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4);

        MediaFormat f = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, w, h);
        f.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
        f.setInteger(MediaFormat.KEY_BIT_RATE, 12_000_000);
        f.setInteger(MediaFormat.KEY_FRAME_RATE, fps);
        f.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
        codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC);
        codec.configure(f, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        input = codec.createInputSurface();
        codec.start();
        drain = new Thread(this::drainLoop, "dvr");
        drain.start();
    }

    long seconds() { return (System.nanoTime() - startNs) / 1_000_000_000L; }
    long megabytes() { return bytes >> 20; }

    private void drainLoop() {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        while (true) {
            int i;
            try { i = codec.dequeueOutputBuffer(info, 20_000); } catch (Exception e) { break; }
            if (i == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                track = muxer.addTrack(codec.getOutputFormat());
                muxer.start();
                muxing = true;
            } else if (i >= 0) {
                ByteBuffer b = codec.getOutputBuffer(i);
                if ((info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0) info.size = 0;
                if (info.size > 0 && muxing && b != null) {
                    b.position(info.offset);
                    b.limit(info.offset + info.size);
                    muxer.writeSampleData(track, b, info);
                    bytes += info.size;
                }
                codec.releaseOutputBuffer(i, false);
                if ((info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) break;
            }
        }
    }

    // after the renderer has stopped drawing into the input surface
    void finish() {
        try { codec.signalEndOfInputStream(); } catch (Exception ignored) { }
        try { drain.join(3000); } catch (InterruptedException ignored) { }
        try { codec.stop(); } catch (Exception ignored) { }
        codec.release();
        input.release();
        try { if (muxing) muxer.stop(); } catch (Exception ignored) { }
        muxer.release();
        try { pfd.close(); } catch (Exception ignored) { }
        ContentValues cv = new ContentValues();
        cv.put(MediaStore.Video.Media.IS_PENDING, 0);
        resolver.update(uri, cv, null, null);
        if (!muxing) resolver.delete(uri, null, null);  // nothing was written
    }
}
