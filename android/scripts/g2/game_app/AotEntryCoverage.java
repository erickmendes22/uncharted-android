// SPDX-License-Identifier: GPL-2.0-or-later
// Driveclub 1d1ab4c541e59cfedd56e2ebd6ac465c98c41329
package dev.unchartedg2.game;

import java.io.BufferedReader;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.TreeSet;

/** Required explicit unit starts, not just the compiler's unsupported-op count. */
final class AotEntryCoverage {
    static List<Long> read(Path path) throws IOException {
        List<Long> entries = new ArrayList<>();
        for (String line : Files.readAllLines(path, StandardCharsets.US_ASCII)) {
            line = line.trim();
            if (line.isEmpty() || line.startsWith("#")) continue;
            entries.add(parseEntry(line));
        }
        return entries;
    }

    private static long parseEntry(String line) throws IOException {
        if (!line.matches("0x[0-9a-fA-F]+")) throw new IOException("Entrada AOT invalida: " + line);
        try {
            long entry = Long.parseLong(line.substring(2), 16);
            if (entry >= (512L << 20)) throw new NumberFormatException();
            return entry;
        } catch (NumberFormatException bad) { throw new IOException("Entrada AOT fora dos limites: " + line); }
    }

    // The ABI 2 runtime records legitimate entry misses separately from guest
    // panics and targets outside the image. Do not compile a backtrace as code.
    static List<Long> misses(Path log) throws IOException {
        TreeSet<Long> result = new TreeSet<>();
        if (Files.isRegularFile(log)) {
            try (BufferedReader r=Files.newBufferedReader(log, StandardCharsets.UTF_8)) {
                for (String line; (line=r.readLine())!=null;) {
                    if (!line.startsWith("miss +0x")) continue;
                    int end=line.indexOf(" kind=",6);
                    if(end<0) continue;
                    result.add(parseEntry(line.substring(6,end)));
                    if(result.size()>1024) throw new IOException("Muitas entradas AOT pendentes");
                }
            }
        }
        return new ArrayList<>(result);
    }

    static List<Long> readHookEntries(Path catalog) throws IOException {
        // `resume=` alone does not create a callable entry for a native hook jump.
        String prefix = "# require-entry ";
        List<Long> entries = new ArrayList<>();
        for (String line : Files.readAllLines(catalog, StandardCharsets.US_ASCII)) {
            if (line.startsWith(prefix)) entries.add(parseEntry(line.substring(prefix.length()).trim()));
        }
        return entries;
    }

    static List<String> write(Path output, List<Long> patched, Path masked) throws IOException {
        TreeSet<Long> entries = new TreeSet<>(patched);
        entries.addAll(read(masked));
        List<String> lines = new ArrayList<>();
        for (long entry : entries) lines.add(String.format(Locale.ROOT, "0x%x", entry));
        Files.write(output, lines, StandardCharsets.US_ASCII);
        return lines;
    }

    static void requireUnits(Path required, Path unitMap) throws IOException {
        requireUnits(required, unitMap, -1);
    }

    static void requireUnits(Path required, Path unitMap, long expectedCount) throws IOException {
        TreeSet<Long> missing = new TreeSet<>(read(required));
        long count = 0, previous = -1;
        try (BufferedReader input = Files.newBufferedReader(unitMap, StandardCharsets.US_ASCII)) {
            for (String line; (line = input.readLine()) != null;) {
                if (!line.startsWith("unit ")) continue;
                String[] fields = line.split("\\s+");
                if (fields.length != 6) throw new IOException("Mapa AOT invalido: " + line);
                try {
                    long start = Long.decode(fields[1]);
                    // This is the compiler's preliminary UnitMeta.end, NOT the
                    // final bbr_unit_end. emitTable normalizes end <= entry to
                    // the next unit (or textEnd). Entry membership is sufficient;
                    // the compiler also checks the final starts equal this map.
                    Long.decode(fields[2]);
                    if (start <= previous || start >= (512L << 20)) throw new NumberFormatException();
                    missing.remove(start);
                    previous = start;
                    ++count;
                } catch (NumberFormatException bad) { throw new IOException("Mapa AOT invalido: " + line); }
            }
        }
        if (count == 0) throw new IOException("Mapa de unidades AOT vazio");
        if (expectedCount >= 0 && count != expectedCount) {
            throw new IOException("Mapa AOT: " + count + " unidades; biblioteca: " + expectedCount);
        }
        if (!missing.isEmpty()) {
            List<String> offsets = new ArrayList<>();
            for (long entry : missing) offsets.add(String.format(Locale.ROOT, "0x%x", entry));
            throw new IOException("Entradas AOT obrigatorias sem unidade: " + String.join(", ", offsets));
        }
    }
}
