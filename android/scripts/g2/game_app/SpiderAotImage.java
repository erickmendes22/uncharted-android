package dev.unchartedg2.game;

import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.Arrays;

/** Apply a verified BBPATCH2 preset to an isolated compiler copy of BBPROBE5. */
final class SpiderAotImage {
    private SpiderAotImage() {}

    static void copyForCompiler(File boot, byte[] patch, File output) throws IOException {
        Files.copy(boot.toPath(), output.toPath(), StandardCopyOption.REPLACE_EXISTING);
        if (patch.length == 0) return;
        try (RandomAccessFile file = new RandomAccessFile(output, "rw")) {
            byte[] magic = new byte[8];
            file.readFully(magic);
            long size = Long.reverseBytes(file.readLong());
            if (!Arrays.equals(magic, "BBPROBE5".getBytes(StandardCharsets.US_ASCII))
                    || size <= 0 || size > file.length() - 16) {
                throw new IOException("Invalid BBPROBE5 image");
            }
            long imageAt = file.length() - size;
            ByteBuffer data = ByteBuffer.wrap(patch).order(ByteOrder.LITTLE_ENDIAN);
            if (data.remaining() < 24) throw new IOException("Incomplete BBPATCH2 header");
            data.get(magic);
            if (!Arrays.equals(magic, "BBPATCH2".getBytes(StandardCharsets.US_ASCII))) {
                throw new IOException("Invalid BBPATCH2 header");
            }
            data.getLong(); // Original pointer base, used by the runtime when it relocates the game.
            long count = data.getLong();
            if (count < 0 || count > data.remaining() / 17) throw new IOException("Invalid patch count");
            byte[] bytes = new byte[4096];
            for (long index = 0; index < count; index++) {
                if (data.remaining() < 16) throw new IOException("Incomplete patch entry");
                long offset = data.getLong();
                long length = data.getLong();
                if (length <= 0 || length > bytes.length || length > data.remaining()
                        || offset < 0 || offset > size - length) throw new IOException("Invalid patch range");
                data.get(bytes, 0, (int) length);
                file.seek(imageAt + offset);
                file.write(bytes, 0, (int) length);
            }
            if (data.hasRemaining()) throw new IOException("Unexpected bytes after BBPATCH2 entries");
        }
    }
}
