package dev.unchartedg2.game;

import java.io.File;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.channels.FileChannel;
import java.nio.file.StandardOpenOption;
import java.util.Map;
import java.util.NavigableSet;
import java.util.TreeMap;
import java.util.TreeSet;

/** Read bb-recomp's function table to select the functions that need a native repair. */
final class SpiderAotUnits {
    private static final int SHT_DYNSYM = 11;
    private static final int SHT_NOBITS = 8;

    static NavigableSet<Long> changedFunctions(File library, File baseline, File selected,
                                                byte[] baselinePatches, byte[] selectedPatches)
            throws IOException {
        NavigableSet<Long> functions = new TreeSet<>();
        try (FileChannel lf = FileChannel.open(library.toPath(), StandardOpenOption.READ);
             FileChannel bf = FileChannel.open(baseline.toPath(), StandardOpenOption.READ);
             FileChannel sf = FileChannel.open(selected.toPath(), StandardOpenOption.READ)) {
            ByteBuffer elf = map(lf), before = map(bf), after = map(sf);
            int table = symbol(elf, "bbr_funcs");
            int count = functionCount(elf, table);
            int image = imageStart(before);
            if (image != imageStart(after) || before.limit() != after.limit())
                throw new IOException("AOT repair images have different layouts");
            for (byte[] recipe : new byte[][]{baselinePatches, selectedPatches}) {
                if (recipe.length == 0) continue;
                ByteBuffer edits = ByteBuffer.wrap(recipe).order(ByteOrder.LITTLE_ENDIAN);
                long writes = edits.getLong(16);
                edits.position(24);
                for (long i = 0; i < writes; ++i) {
                    int start = Math.toIntExact(edits.getLong()), size = Math.toIntExact(edits.getLong());
                    edits.position(edits.position() + size);
                    for (int offset = start; offset < start + size; ++offset) {
                        if (before.get(image + offset) == after.get(image + offset)) continue;
                        int low = 0, high = count;
                        while (low < high) {
                            int mid = (low + high) >>> 1;
                            if (elf.getInt(table + 16 * mid) <= offset) low = mid + 1;
                            else high = mid;
                        }
                        if (low > 0 && offset < elf.getInt(table + 16 * (low - 1) + 4))
                            functions.add(Integer.toUnsignedLong(elf.getInt(table + 16 * (low - 1))));
                    }
                }
            }
        }
        return functions;
    }

    static Map<Long, String> catalogs(File library, File boot) throws IOException {
        Map<Long, String> result = new TreeMap<>();
        try (FileChannel lf = FileChannel.open(library.toPath(), StandardOpenOption.READ);
             FileChannel bf = FileChannel.open(boot.toPath(), StandardOpenOption.READ)) {
            ByteBuffer elf = map(lf), image = map(bf);
            int base = imageStart(image), imageSize = image.limit() - base;
            int funcs = symbol(elf, "bbr_funcs"), functions = functionCount(elf, funcs);
            int dirty = symbol(elf, "bbr_dirty"), countAt = symbol(elf, "bbr_unit_count");
            if (dirty == -1) return result; // A zero-filled dirty table has no file bytes.
            long count = elf.getLong(countAt);
            if (count <= 0 || !within(elf, dirty, count)) throw new IOException("Invalid AOT unit table");
            for (int i = 0; i < functions; ++i) {
                int rec = funcs + i * 16;
                int low = elf.getInt(rec), high = elf.getInt(rec + 4);
                int first = elf.getInt(rec + 8), size = elf.getInt(rec + 12);
                if (low < 0 || high <= low || high > imageSize || first < 0 || size <= 0
                        || first + (long) size > count) continue;
                for (int u = first; u < first + size; ++u) {
                    if (elf.get(dirty + u) == 0) continue;
                    String catalog = catalog(image, base, low, high);
                    if (!catalog.isEmpty()) result.put((long) low, catalog);
                    break;
                }
            }
        }
        return result;
    }

    private static int functionCount(ByteBuffer elf, int table) throws IOException {
        long functions = elf.getLong(symbol(elf, "bbr_func_count"));
        if (functions <= 0 || functions > elf.limit() / 16 || !within(elf, table, functions * 16))
            throw new IOException("Invalid AOT function table");
        return (int) functions;
    }

    private static int imageStart(ByteBuffer image) throws IOException {
        long size = image.getLong(8);
        if (image.getLong(0) != 0x3545424f52504242L || size <= 0 || size > image.limit() - 112)
            throw new IOException("Invalid prepared AOT image");
        return image.limit() - (int) size;
    }

    private static String catalog(ByteBuffer image, int base, int low, int high) {
        StringBuilder out = new StringBuilder();
        for (int pc = low; pc < high; ++pc) {
            int len = instructionLength(image, base + pc, base + high);
            if (len == 0 || pc + len >= high) continue;
            out.append("hook 0x").append(Integer.toHexString(pc)).append(' ').append(len)
                    .append(" regs skip resume=0x").append(Integer.toHexString(pc + len)).append('\n');
            pc += len - 1;
        }
        return out.toString();
    }

    private static int instructionLength(ByteBuffer image, int at, int end) {
        if (end - at < 5 || (image.get(at) & 255) != 0xc4
                || (image.get(at + 1) & 31) != 2 || (image.get(at + 2) & 3) != 1) return 0;
        int opcode = image.get(at + 3) & 255, modrm = image.get(at + 4) & 255;
        int mod = modrm >>> 6, rm = modrm & 7;
        if (mod == 3 || (!(opcode >= 0x2c && opcode <= 0x2f) && opcode != 0x8c && opcode != 0x8e)) return 0;
        int len = 5;
        if (rm == 4) {
            if (end - at < 6) return 0;
            rm = image.get(at + len++) & 7;
        }
        len += mod == 2 || (mod == 0 && rm == 5) ? 4 : mod == 1 ? 1 : 0;
        return len <= end - at ? len : 0;
    }

    private static ByteBuffer map(FileChannel file) throws IOException {
        if (file.size() < 112 || file.size() >= Integer.MAX_VALUE) throw new IOException("Invalid AOT file");
        return file.map(FileChannel.MapMode.READ_ONLY, 0, file.size()).order(ByteOrder.LITTLE_ENDIAN);
    }

    private static boolean within(ByteBuffer file, long offset, long size) {
        return offset >= 0 && size >= 0 && offset <= file.limit() - size;
    }

    private static int symbol(ByteBuffer elf, String name) throws IOException {
        long sectionTable = elf.getLong(40);
        int sectionSize = Short.toUnsignedInt(elf.getShort(58));
        int count = Short.toUnsignedInt(elf.getShort(60));
        if (elf.getInt(0) != 0x464c457f || elf.getShort(4) != 0x0102 || sectionSize != 64
                || !within(elf, sectionTable, (long) sectionSize * count)) throw new IOException("Invalid AOT ELF");
        for (int i = 0; i < count; ++i) {
            int section = (int) sectionTable + sectionSize * i;
            if (elf.getInt(section + 4) != SHT_DYNSYM) continue;
            long symbols = elf.getLong(section + 24), size = elf.getLong(section + 32);
            int strIndex = elf.getInt(section + 40);
            if (strIndex < 0 || strIndex >= count || elf.getLong(section + 56) != 24
                    || !within(elf, symbols, size)) throw new IOException("Invalid AOT symbol table");
            int strings = (int) sectionTable + sectionSize * strIndex;
            long str = elf.getLong(strings + 24), strSize = elf.getLong(strings + 32);
            if (!within(elf, str, strSize)) throw new IOException("Invalid AOT string table");
            for (int at = (int) symbols; at + 24L <= symbols + size; at += 24) {
                int strOff = elf.getInt(at), sec = Short.toUnsignedInt(elf.getShort(at + 6));
                if (strOff < 0 || strOff + name.length() >= strSize || sec == 0 || sec >= count) continue;
                int key = (int) str + strOff, n = 0;
                while (n < name.length() && elf.get(key + n) == name.charAt(n)) ++n;
                if (n != name.length() || elf.get(key + n) != 0) continue;
                int def = (int) sectionTable + sectionSize * sec;
                if (elf.getInt(def + 4) == SHT_NOBITS && name.equals("bbr_dirty")) return -1;
                long delta = elf.getLong(at + 8) - elf.getLong(def + 16);
                long offset = elf.getLong(def + 24) + delta, bytes = elf.getLong(at + 16);
                if (delta < 0 || delta > elf.getLong(def + 32) - bytes || !within(elf, offset, bytes))
                    throw new IOException("Invalid AOT symbol " + name);
                return (int) offset;
            }
        }
        throw new IOException("The cached AOT library lacks " + name);
    }
}
