// SPDX-License-Identifier: Apache-2.0
import androidx.media3.common.C;
import androidx.media3.common.DataReader;
import androidx.media3.common.Format;
import androidx.media3.common.MimeTypes;
import androidx.media3.common.util.ParsableByteArray;
import androidx.media3.extractor.ExtractorOutput;
import androidx.media3.extractor.SeekMap;
import androidx.media3.extractor.TrackOutput;
import androidx.media3.extractor.ts.DtsReader;
import androidx.media3.extractor.ts.TsPayloadReader;
import java.io.DataInputStream;
import java.security.MessageDigest;
import java.util.HexFormat;

/** Feed elementary stream chunks to Media3 without an AU table or burst count. */
public final class Media3Receiver implements ExtractorOutput, TrackOutput {
    private final MessageDigest hash;
    private int segment, chunk, pending;
    private Format format;

    private Media3Receiver(MessageDigest hash) {
        this.hash = hash;
    }

    public TrackOutput track(int id, int type) { return this; }
    public void endTracks() {}
    public void seekMap(SeekMap map) { throw new AssertionError(); }
    public void format(Format format) { this.format = format; }

    public int sampleData(DataReader data, int length, boolean end, int part) {
        throw new AssertionError();
    }

    public void sampleData(ParsableByteArray data, int length, int part) {
        hash.update(data.getData(), data.getPosition(), length);
        data.skipBytes(length);
        pending += length;
    }

    public void sampleMetadata(long timeUs, int flags, int size, int offset, CryptoData crypto) {
        if (offset != 0 || size != pending) throw new AssertionError("incomplete sample");
        String description = format == null ? "unset 0 0"
                : format.sampleMimeType + " " + format.sampleRate + " " + format.channelCount;
        System.out.println(segment + " " + chunk + " " + timeUs + " " + (flags & C.BUFFER_FLAG_KEY_FRAME)
                           + " " + size + " " + HexFormat.of().formatHex(hash.digest())
                           + " " + description);
        pending = 0;
    }

    private void receive(DataInputStream input) throws Exception {
        DtsReader reader = new DtsReader(null, 0, 5408, MimeTypes.VIDEO_MP2T);
        reader.createTracks(this, new TsPayloadReader.TrackIdGenerator(1, 1));
        int segments = input.readInt();
        for (segment = 0; segment < segments; ++segment) {
            if (segment > 0) {
                reader.seek();
                // Discard uncommitted TrackOutput data on the same discontinuity.
                hash.reset();
                pending = 0;
            }
            int chunks = input.readInt();
            for (chunk = 0; chunk < chunks; ++chunk) {
                long timeUs = input.readLong();
                if (timeUs >= 0) reader.packetStarted(timeUs, 0);
                byte[] data = new byte[input.readUnsignedShort()];
                input.readFully(data);
                reader.consume(new ParsableByteArray(data));
            }
        }
        reader.endOfInputReached();
    }

    public static void main(String[] args) throws Exception {
        // Enable Media3's test bounds checks explicitly on the desktop JVM.
        ParsableByteArray.setShouldEnforceLimitOnLegacyMethods(true);
        new Media3Receiver(MessageDigest.getInstance("SHA-256")).receive(new DataInputStream(System.in));
    }
}
