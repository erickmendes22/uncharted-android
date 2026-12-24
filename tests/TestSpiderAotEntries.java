package dev.unchartedg2.game;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;
import java.util.Set;
import java.util.TreeSet;

public final class TestSpiderAotEntries {
    public static void main(String[] args) throws Exception {
        Path boot = Files.createTempFile("spider-switch", ".bin");
        Path log = Files.createTempFile("spider-misses", ".log");
        try {
            Files.writeString(log, "# bb aot misses old\nmiss +0x82 kind=call\n"
                    + "# bb aot misses current\nmiss +0x81 kind=jump\nmiss +0x81 kind=unwind\n"
                    + "miss +0x83 kind=patched\npanic +0x84 kind=call\nmiss +0x201 kind=call\n");
            var reported = SpiderAotEntries.reported(log.toFile(), true);
            if (!reported.equals(Set.of(0x81L, 0x201L))) throw new AssertionError(reported);
            if (!SpiderAotEntries.reported(log.toFile(), false).contains(0x82L))
                throw new AssertionError("scoped profile lost an older entry");
            ByteBuffer image = ByteBuffer.allocate(216 + 1024).order(ByteOrder.LITTLE_ENDIAN);
            image.putLong(0, 0x3545424f52504242L).putLong(8, 1024).putLong(24, 2).putLong(96, 1);
            image.position(168);
            image.putLong(0).putLong(512).putLong(5).putLong(512).putLong(512).putLong(4);
            String code = "80fa010f8747000000488b074c8d0dad010000496314914989c04c01ca490fc8ffe2";
            byte[] test = new byte[code.length() / 2];
            for (int i = 0; i < test.length; i++)
                test[i] = (byte) Integer.parseInt(code, 2 * i, 2 * i + 2, 16);
            image.position(216 + 0x40);
            image.put(test);
            image.putInt(216 + 512, 0x62 - 512).putInt(216 + 516, 0x76 - 512);
            Files.write(boot, image.array());
            var entries = SpiderAotEntries.scan(boot.toFile(), reported).entries;
            if (!entries.equals(Set.of(0x62L, 0x76L, 0x81L))) throw new AssertionError(entries);
            image.putInt(216 + 516, 0x201 - 512);
            Files.write(boot, image.array());
            entries = SpiderAotEntries.scan(boot.toFile(), reported).entries;
            if (!entries.equals(Set.of(0x81L))) throw new AssertionError(entries);

            var guarded = "83fa01498b06488945e80f875000000089d0488d0d67010000486304814801c8ffe0";
            byte[] guardedCode = new byte[guarded.length() / 2];
            for (int i = 0; i < guardedCode.length; ++i)
                guardedCode[i] = (byte) Integer.parseInt(guarded, i * 2, i * 2 + 2, 16);
            image.position(216 + 0x80);
            image.put(guardedCode);
            image.putInt(216 + 512, 0xa2 - 512).putInt(216 + 516, 0xba - 512);
            Files.write(boot, image.array());
            var scan = SpiderAotEntries.scan(boot.toFile(), List.of(0xa2L));
            if (!scan.entries.equals(Set.of(0xa2L, 0xbaL))
                    || !scan.repairs.equals(List.of(Set.of(0xa2L, 0xbaL))))
                throw new AssertionError(scan.entries + " " + scan.repairs);
            image.putInt(216 + 516, 0xe1 - 512);
            Files.write(boot, image.array());
            scan = SpiderAotEntries.scan(boot.toFile(), List.of());
            if (!scan.entries.isEmpty() || !scan.repairs.isEmpty()) throw new AssertionError(scan.entries);

            var exactProfile = new TreeSet<Long>();
            SpiderAotEntries.addKnownEntries(
                    "29f6cf9ac136b679b988a49ae45c3a99787c267519ee860039c731511c892e84",
                    exactProfile);
            if (!exactProfile.equals(new TreeSet<>(Set.of(0x268d172L))))
                throw new AssertionError("known AOT miss was not seeded for the matching game profile");
            var otherProfile = new TreeSet<Long>();
            SpiderAotEntries.addKnownEntries("different-game-profile", otherProfile);
            if (!otherProfile.isEmpty())
                throw new AssertionError("Spider-Man AOT repair leaked to another game profile");
        } finally {
            Files.deleteIfExists(boot);
            Files.deleteIfExists(log);
        }
    }
}
