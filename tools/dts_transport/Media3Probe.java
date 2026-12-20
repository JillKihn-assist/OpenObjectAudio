// SPDX-License-Identifier: Apache-2.0
import androidx.media3.common.C;
import androidx.media3.extractor.DtsUtil;
import java.nio.ByteBuffer;
import java.util.concurrent.atomic.AtomicInteger;

/** Parse a continuous elementary stream without receiving packet offsets. */
public final class Media3Probe {
    public static void main(String[] args) throws Exception {
        ByteBuffer stream = ByteBuffer.wrap(System.in.readAllBytes());
        AtomicInteger chunkId = new AtomicInteger();
        long duration = C.TIME_UNSET;
        int rate = C.RATE_UNSET_INT;
        String mime = null;
        while (stream.hasRemaining()) {
            int start = stream.position();
            int type = DtsUtil.getFrameType(stream.getInt(start));
            boolean hd = type == DtsUtil.FRAME_TYPE_EXTENSION_SUBSTREAM;
            if (!hd && type != DtsUtil.FRAME_TYPE_UHD_SYNC && type != DtsUtil.FRAME_TYPE_UHD_NON_SYNC)
                throw new IllegalArgumentException("Unknown frame at " + start);
            byte[] prefix = new byte[hd ? 7 : 6];
            stream.duplicate().get(prefix);
            int size = hd ? DtsUtil.parseDtsHdHeaderSize(prefix) : DtsUtil.parseDtsUhdHeaderSize(prefix);
            byte[] header = new byte[size];
            stream.get(header);
            DtsUtil.DtsHeader frame = hd ? DtsUtil.parseDtsHdHeader(header)
                                         : DtsUtil.parseDtsUhdHeader(header, chunkId);
            if (frame.frameSize < size || frame.frameSize > stream.limit() - start)
                throw new IllegalArgumentException("Bad frame length at " + start);
            // Predictive frames and ExSS headers without static fields inherit the last clock.
            if (frame.frameDurationUs != C.TIME_UNSET) duration = frame.frameDurationUs;
            if (frame.sampleRate != C.RATE_UNSET_INT) rate = frame.sampleRate;
            if (frame.mimeType != null) mime = frame.mimeType;
            System.out.println(frame.frameSize + " " + duration + " " + rate + " " + mime);
            stream.position(start + frame.frameSize);
        }
    }
}
