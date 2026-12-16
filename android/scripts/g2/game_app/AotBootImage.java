// SPDX-License-Identifier: GPL-2.0-or-later
// Adapted from Driveclub 1d1ab4c541e59cfedd56e2ebd6ac465c98c41329
package dev.unchartedg2.game;

import java.io.EOFException;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.TreeMap;
import java.util.TreeSet;

/** Convert the named loader image to bb-recomp's input without changing the runtime image. */
final class AotBootImage {
    private static final long PAGE_SIZE = 4096;
    private static final long PATCH_BASE = 0x400000;
    private static final int MAX_PATCHES = 10000;

    private static long word(RandomAccessFile file) throws IOException {
        return Long.reverseBytes(file.readLong());
    }

    private static void put(RandomAccessFile file, long value) throws IOException {
        file.writeLong(Long.reverseBytes(value));
    }

    private static long count(RandomAccessFile file, long maximum) throws IOException {
        long n = word(file);
        if (n < 0 || n > maximum) throw new IOException("Tabela AOT fora dos limites");
        return n;
    }

    private static void magic(RandomAccessFile file, String expected) throws IOException {
        byte[] id = new byte[8];
        file.readFully(id);
        if (!expected.equals(new String(id, StandardCharsets.US_ASCII))) {
            throw new IOException("Formato de preparação incompatível com AOT: " + expected);
        }
    }

    private static byte[] read(RandomAccessFile file, int n) throws IOException {
        byte[] bytes = new byte[n];
        file.readFully(bytes);
        return bytes;
    }

    private static void copy(RandomAccessFile from, RandomAccessFile to, long size) throws IOException {
        byte[] bytes = new byte[256 * 1024];
        while (size > 0) {
            int n = (int) Math.min(size, bytes.length);
            from.readFully(bytes, 0, n);
            to.write(bytes, 0, n);
            size -= n;
        }
    }

    private static final class Segment {
        final long start, size, flags, lengthPosition;
        long compilerSize;

        Segment(long start, long size, long flags, long lengthPosition) {
            this.start = start;
            this.size = size;
            this.flags = flags;
            this.lengthPosition = lengthPosition;
            this.compilerSize = size;
        }

        boolean contains(long offset, long length, boolean includePadding) {
            long extent = includePadding ? (size + PAGE_SIZE - 1) & -PAGE_SIZE : size;
            return offset >= start && length <= extent && offset - start <= extent - length;
        }
    }

    private static final class Relocation {
        final long position, kind, addend;

        Relocation(long position, long kind, long addend) {
            this.position = position;
            this.kind = kind;
            this.addend = addend;
        }
    }

    static List<Long> write(Path boot, Path patches, Path output, Path moduleList) throws IOException {
        try (RandomAccessFile src = new RandomAccessFile(boot.toFile(), "r");
             RandomAccessFile dst = new RandomAccessFile(output.toFile(), "rw")) {
            magic(src, "BBPROBE5");
            dst.setLength(0);
            dst.write("BBPROBE5".getBytes(StandardCharsets.US_ASCII));

            long[] header = new long[12];
            for (int i = 0; i < header.length; i++) header[i] = word(src);
            long size = header[0], entry = header[1], segments = header[2], relocations = header[3];
            long imports = header[4], modules = header[11];
            if (size <= 0 || size > (512L << 20) || entry < 0 || entry >= size ||
                    segments <= 0 || segments > 64 || relocations < 0 || relocations > 1000000 ||
                    imports < 0 || imports > 100000 || modules <= 0 || modules > 16 ||
                    (header[5] & ~1L) != 0) {
                throw new IOException("Cabeçalho do executável vinculado inválido para AOT");
            }
            for (long value : header) put(dst, value);
            List<String> names = new ArrayList<>();
            String[] prx={"libc.prx","libSceFios2.prx","libSceNpCppWebApi.prx"};
            if(modules!=3)throw new IOException("AOT requer os três módulos do Elden Ring");
            List<Long> starts=new ArrayList<>();
            starts.add(entry);
            for(int i=0;i<modules;i++) {
                long base=word(src), bytes=word(src), init=word(src);
                if(base<0 || bytes<=0 || base>size-bytes || init<base || init>=base+bytes)
                    throw new IOException("Módulo vinculado fora da imagem");
                starts.add(init);
                put(dst,base);put(dst,bytes);put(dst,init);copy(src,dst,32);
                names.add("{\"file\":\"sce_module/"+prx[i]+"\"}");
            }
            long bindings = count(src, imports);
            put(dst, bindings);
            copy(src, dst, bindings * 24);
            List<Segment> spans = new ArrayList<>();
            for (int i = 0; i < segments; i++) {
                long start = count(src, size), length = count(src, size - start), flags = count(src, 7);
                put(dst, start);
                spans.add(new Segment(start, length, flags, dst.getFilePointer()));
                put(dst, length);
                put(dst, flags);
            }
            if (spans.stream().noneMatch(s -> (s.flags & 1) != 0 && s.contains(entry, 1, false))) {
                throw new IOException("Entrada AOT fora dos segmentos executáveis");
            }
            copy(src, dst, imports * 128);
            TreeMap<Long, Relocation> slots = new TreeMap<>();
            for (int i = 0; i < relocations; i++) {
                long pos = dst.getFilePointer(), at = count(src, size - 8);
                long kind = word(src), value = word(src), addend = word(src);
                // The loader permits ordered duplicate relocation targets; update
                // the final record, which determines the bytes visible at runtime.
                slots.put(at, new Relocation(pos, kind, addend));
                put(dst, at);
                put(dst, kind);
                put(dst, value);
                put(dst, addend);
            }
            long image = dst.getFilePointer();
            if (src.length() - src.getFilePointer() != size) throw new EOFException("Imagem AOT truncada");
            copy(src, dst, size);
            List<Long> entries = new ArrayList<>(starts);
            if(patches!=null) entries.addAll(applyPatches(patches, dst, image, size, spans, slots));
            String json = "{\"modules\":[" + String.join(",", names) + "]}";
            Files.write(moduleList, json.getBytes(StandardCharsets.UTF_8));
            return entries;
        }
    }

    private static List<Long> applyPatches(Path path, RandomAccessFile output, long image, long imageSize,
                                     List<Segment> segments, TreeMap<Long, Relocation> slots) throws IOException {
        TreeSet<Long> entries = new TreeSet<>();
        try (RandomAccessFile patches = new RandomAccessFile(path.toFile(), "r")) {
            magic(patches, "BBPATCH2");
            if (word(patches) != PATCH_BASE) throw new IOException("Base do patch AOT inválida");
            long records = count(patches, MAX_PATCHES);
            for (long i = 0; i < records; i++) {
                long offset = count(patches, imageSize);
                int length = (int) count(patches, Math.min(4096, imageSize - offset));
                if (length == 0) throw new IOException("Patch AOT vazio");
                Segment owner = patchOwner(segments, offset, length);
                // The runtime maps complete pages; the compiler sees exact segment lengths.
                // Extend only to the last actual write, and seed every separately injected
                // executable record in the ORIGINAL padding (including disjoint epilogues).
                // Ordinary in-segment patches and non-executable data never become entries.
                if (!owner.contains(offset, length, false)) {
                    long end = offset + length;
                    for (Segment other : segments) {
                        if (other != owner && other.start < end && other.start + other.size > owner.start + owner.size) {
                            throw new IOException("Patch AOT invade outro segmento vinculado");
                        }
                    }
                    owner.compilerSize = Math.max(owner.compilerSize, end - owner.start);
                    if ((owner.flags & 1) != 0 && offset >= owner.start + owner.size) entries.add(offset);
                }
                byte[] bytes = read(patches, length);
                for (Map.Entry<Long, Relocation> slot :
                        slots.subMap(Math.max(0, offset - 7), true, offset + length, false).entrySet()) {
                    long address = slot.getKey();
                    Relocation relocation = slot.getValue();
                    if (relocation.kind != 0 || relocation.addend != 0 ||
                            address < offset || address > offset + length - 8) {
                        throw new IOException("Patch AOT sobrepõe uma relocação incompatível");
                    }
                    long value = 0;
                    for (int b = 0; b < 8; b++) value |= (long) (bytes[(int) (address - offset) + b] & 0xff) << (8 * b);
                    if (value < PATCH_BASE) throw new IOException("Ponteiro AOT do patch inválido");
                    long relative = value - PATCH_BASE;
                    if (segments.stream().noneMatch(s -> s.contains(relative, 1, false))) {
                        throw new IOException("Ponteiro AOT do patch fora dos segmentos vinculados");
                    }
                    output.seek(relocation.position + 16);
                    put(output, relative);
                }
                output.seek(image + offset);
                output.write(bytes);
            }
            if (patches.getFilePointer() != patches.length()) throw new IOException("Dados extras na tabela de patches AOT");
        }
        // The input-only header advertises the code the loader already makes available.
        // Do not modify BBPROBE5 or round a whole data page into executable memory.
        for (Segment segment : segments) {
            if (segment.compilerSize != segment.size) {
                output.seek(segment.lengthPosition);
                put(output, segment.compilerSize);
            }
        }
        return new ArrayList<>(entries);
    }

    private static Segment patchOwner(List<Segment> segments, long offset, long length) throws IOException {
        Segment owner = null;
        for (Segment s : segments) {
            if (!s.contains(offset, length, true)) continue;
            if (owner != null) throw new IOException("Patch AOT em segmentos ambiguos");
            owner = s;
        }
        if (owner == null) throw new IOException("Patch AOT fora do segmento vinculado");
        return owner;
    }
}
