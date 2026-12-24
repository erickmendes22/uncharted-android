package dev.unchartedg2.game;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.channels.FileChannel;
import java.nio.file.Files;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.List;
import java.util.NavigableSet;
import java.util.TreeSet;
import java.util.regex.Pattern;

/** Guest entries which need explicit coverage when bb-recomp prepares this image. */
final class SpiderAotEntries {
    private static final long BOOT5 = 0x3545424f52504242L;
    // This exact prepared Spider-Man image stopped at a missing native entry (+0x268d172).
    // Seed it before the first AOT launch so the app compiles the repair
    // instead of reaching the strict miss exit. The profile is derived from the complete boot
    // image and baseline patch recipe, so this does not affect other game versions.
    private static final String SPIDER_PROFILE_268D172 =
            "29f6cf9ac136b679b988a49ae45c3a99787c267519ee860039c731511c892e84";
    private static final long SPIDER_ENTRY_268D172 = 0x268d172L;
    private static final Pattern MISSING = Pattern.compile(
            "^miss \\+0x([0-9a-fA-F]{1,8}) kind=(?:call|jump|unwind)(?:\\s|$)");

    // A bounded 8-bit switch. The r9-relative table is loaded into rdx and the intervening
    // register move and byte swap make the original compiler miss the indirect targets.
    // -1 denotes the case limit or a signed displacement.
    private static final int[] SWITCH = {
        0x80, 0xfa, -1, 0x0f, 0x87, -1, -1, -1, -1,
        0x48, 0x8b, 0x07, 0x4c, 0x8d, 0x0d, -1, -1, -1, -1,
        0x49, 0x63, 0x14, 0x91, 0x49, 0x89, 0xc0, 0x4c, 0x01, 0xca,
        0x49, 0x0f, 0xc8, 0xff, 0xe2
    };
    // cmp edx,limit; save the stack canary without changing flags; ja default;
    // lea rcx,[table]; movsxd rax,[rcx+rax*4]; add rax,rcx; jmp rax.
    private static final int[] GUARDED_SWITCH = {
        0x83, 0xfa, -1, 0x49, 0x8b, 0x06, 0x48, 0x89, 0x45, 0xe8,
        0x0f, 0x87, -1, -1, -1, -1, 0x89, 0xd0, 0x48, 0x8d, 0x0d,
        -1, -1, -1, -1, 0x48, 0x63, 0x04, 0x81, 0x48, 0x01, 0xc8, 0xff, 0xe0
    };

    static final class Scan {
        final NavigableSet<Long> entries = new TreeSet<>();
        final List<NavigableSet<Long>> repairs = new ArrayList<>();
    }

    private SpiderAotEntries() {}

    static void addKnownEntries(String profile, NavigableSet<Long> entries) {
        if (SPIDER_PROFILE_268D172.equals(profile)) {
            entries.add(SPIDER_ENTRY_268D172);
        }
    }

    static NavigableSet<Long> reported(File log, boolean lastSession) throws IOException {
        NavigableSet<Long> entries = new TreeSet<>();
        if (!log.isFile()) return entries;
        try (BufferedReader input = Files.newBufferedReader(log.toPath())) {
            for (String line; (line = input.readLine()) != null;) {
                if (lastSession && line.startsWith("# bb aot misses ")) entries.clear();
                var match = MISSING.matcher(line);
                if (match.find()) entries.add(Long.parseLong(match.group(1), 16));
            }
        }
        return entries;
    }

    static String compilerEntries(Iterable<Long> entries) {
        StringBuilder result = new StringBuilder();
        for (long entry : entries) result.append("0x").append(Long.toHexString(entry)).append('\n');
        return result.toString();
    }

    static Scan scan(File boot, Iterable<Long> reported) throws IOException {
        try (FileChannel file = FileChannel.open(boot.toPath(), StandardOpenOption.READ)) {
            long fileSize = file.size();
            if (fileSize < 112 || fileSize > Integer.MAX_VALUE) throw new IOException("Invalid AOT image size");
            ByteBuffer bytes = file.map(FileChannel.MapMode.READ_ONLY, 0, fileSize)
                    .order(ByteOrder.LITTLE_ENDIAN);
            long imageSize = bytes.getLong(8);
            if (bytes.getLong(0) != BOOT5 || imageSize <= 0 || imageSize > fileSize - 112)
                throw new IOException("Invalid BBPROBE5 image for AOT");
            int image = (int) (fileSize - imageSize);
            List<Range> ranges = readRanges(bytes, image, imageSize);
            Scan scan = new Scan();
            for (long offset : reported)
                if (ranges.stream().anyMatch(range -> range.executable && range.contains(offset, 1)))
                    scan.entries.add(offset);
            for (Range range : ranges) {
                if (!range.executable) continue;
                discoverSwitches(bytes, image, range, ranges, SWITCH, 9, 19, scan.entries, null);
                discoverSwitches(bytes, image, range, ranges, GUARDED_SWITCH, 16, 25,
                        scan.entries, scan.repairs);
            }
            return scan;
        }
    }

    private static final class Range {
        final long start, end;
        final boolean executable;
        Range(long start, long size, long flags) {
            this.start = start;
            this.end = start + size;
            executable = (flags & 1) != 0;
        }
        boolean contains(long offset, long size) { return offset >= start && offset <= end - size; }
    }

    private static List<Range> readRanges(ByteBuffer bytes, int image, long imageSize) throws IOException {
        long count = bytes.getLong(24);
        long modules = bytes.getLong(96);
        if (count <= 0 || count > 64 || modules <= 0 || modules > 16)
            throw new IOException("Invalid BBPROBE5 module or segment count");
        int table = 104 + (int) modules * 56;
        if (table > image - 8) throw new IOException("Truncated BBPROBE5 module table");
        long bindings = bytes.getLong(table);
        long segments = table + 8L;
        if (bindings < 0 || bindings > (image - segments) / 24)
            throw new IOException("Invalid BBPROBE5 bindings");
        segments += bindings * 24;
        if (count > (image - segments) / 24) throw new IOException("Truncated BBPROBE5 segments");
        List<Range> ranges = new ArrayList<>();
        for (int i = 0; i < count; i++) {
            int at = (int) segments + i * 24;
            long start = bytes.getLong(at), size = bytes.getLong(at + 8), flags = bytes.getLong(at + 16);
            if (start < 0 || size <= 0 || start > imageSize - size || flags < 0 || flags > 7)
                throw new IOException("Invalid BBPROBE5 segment");
            ranges.add(new Range(start, size, flags));
        }
        return ranges;
    }

    private static void discoverSwitches(ByteBuffer bytes, int image, Range code, List<Range> ranges,
                                         int[] pattern, int branchEnd, int leaEnd,
                                         NavigableSet<Long> entries, List<NavigableSet<Long>> repairs) {
        int end = image + (int) code.end - pattern.length;
        for (int at = image + (int) code.start; at <= end; at++) {
            if ((bytes.get(at) & 0xff) != pattern[0] || (bytes.get(at + 1) & 0xff) != pattern[1]) continue;
            if (!matchesSwitch(bytes, at, pattern)) continue;
            long start = (long) at - image;
            long firstCase = start + pattern.length;
            long outOfBounds = start + branchEnd + bytes.getInt(at + branchEnd - 4);
            if (outOfBounds < firstCase || !code.contains(outOfBounds, 1)) continue;
            long table = start + leaEnd + bytes.getInt(at + leaEnd - 4);
            int bound = Byte.toUnsignedInt(bytes.get(at + 2));
            if (pattern == GUARDED_SWITCH && bound >= 128) continue; // cmp edx uses a signed imm8
            int count = bound + 1;
            if (ranges.stream().noneMatch(range -> range.contains(table, 4L * count))) continue;

            List<Long> targets = new ArrayList<>();
            for (int index = 0; index < count; index++) {
                long target = table + bytes.getInt(image + (int) table + index * 4);
                if (target < firstCase || target > outOfBounds) break;
                targets.add(target);
            }
            if (targets.size() != count) continue;
            entries.addAll(targets);
            if (repairs != null) repairs.add(new TreeSet<>(targets));
        }
    }

    private static boolean matchesSwitch(ByteBuffer bytes, int at, int[] pattern) {
        for (int i = 2; i < pattern.length; i++)
            if (pattern[i] >= 0 && (bytes.get(at + i) & 0xff) != pattern[i]) return false;
        return true;
    }
}
