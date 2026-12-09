package dev.unchartedg2.game;

import android.content.Context;
import android.os.SystemClock;
import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.RandomAccessFile;
import java.io.Writer;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.security.MessageDigest;
import java.util.List;
import java.util.NavigableSet;
import java.util.function.Consumer;

/** Build and cache ARM64 code locally from the exact prepared game and selected patches. */
final class SpiderAot {
    private static final String FORMAT = "bb-recomp-1.3.0/armv8.2/O2/resume/no-callee-saved/no-tso";
    private static final String ENTRY_FORMAT = "bounded-switch-entries-v1";
    private static final String[] BUNDLE = {
        "helpers-aarch64.o", "libbbcpu-stub.so", "libm.so", "libclang_rt.builtins-aarch64-android.a"
    };
    private SpiderAot() {}

    private static File root(Context context) { return new File(context.getFilesDir(), "spider-aot"); }
    static File library(Context context) { return new File(root(context), "libspideraot.so"); }
    static File missLog(Context context) throws IOException {
        File dir = root(context);
        List<String> profile = readProfile(new File(dir, "profile.txt"));
        return profile.size() == 2 && profile.get(0).matches("[0-9a-f]{64}")
                ? profileMissLog(dir, profile.get(0)) : new File(dir, "aot-misses.log");
    }
    private static List<String> readProfile(File marker) throws IOException {
        return marker.isFile() ? Files.readAllLines(marker.toPath(), StandardCharsets.US_ASCII) : List.of();
    }
    private static File profileMissLog(File dir, String profile) {
        return new File(dir, "aot-misses-" + profile + ".log");
    }
    private static File compiler(Context context) {
        return new File(context.getApplicationInfo().nativeLibraryDir, "libbbrecomp.so");
    }
    static boolean available(Context context) { return compiler(context).isFile(); }

    static void compile(Context context, File game, File boot, byte[] patches, Consumer<String> status)
            throws Exception {
        if (!available(context)) throw new IOException("ARM64 compiler missing");
        File dir = root(context), cacheKey = new File(dir, "profile.txt"), lib = library(context);
        File work = new File(dir, "work"), bundle = new File(dir, "bundle");
        Files.createDirectories(work.toPath());
        Files.createDirectories(bundle.toPath());

        MessageDigest sha = MessageDigest.getInstance("SHA-256");
        sha.update(FORMAT.getBytes(StandardCharsets.US_ASCII));
        // Include separate hashes so even different input lengths cannot produce the same byte stream.
        MessageDigest bootHash = MessageDigest.getInstance("SHA-256");
        try (InputStream input = Files.newInputStream(boot.toPath())) {
            byte[] buffer = new byte[1024 * 1024];
            for (int n; (n = input.read(buffer)) != -1;) bootHash.update(buffer, 0, n);
        }
        sha.update(bootHash.digest());
        String profile = PatchRecipe.hex(sha.digest(patches));
        List<String> active = readProfile(cacheKey);
        File misses = profileMissLog(dir, profile);
        NavigableSet<Long> reported = SpiderAotEntries.reported(misses, false);
        if (active.equals(List.of(profile))) {
            // Import the old global log only if its cached executable and patches match.
            NavigableSet<Long> old = SpiderAotEntries.reported(new File(dir, "aot-misses.log"), true);
            old.removeAll(reported);
            try (Writer notes = Files.newBufferedWriter(misses.toPath(), StandardCharsets.US_ASCII,
                    StandardOpenOption.CREATE, StandardOpenOption.APPEND)) {
                for (long offset : old) notes.write("miss +0x" + Long.toHexString(offset) + " kind=jump\n");
            }
            reported.addAll(old);
        }
        sha.update(ENTRY_FORMAT.getBytes(StandardCharsets.US_ASCII));
        String entryKey = PatchRecipe.hex(sha.digest(
                SpiderAotEntries.compilerEntries(reported).getBytes(StandardCharsets.US_ASCII)));
        List<String> nextProfile = List.of(profile, entryKey);
        if (active.equals(nextProfile) && isArm64Library(lib)) return;

        File selectedBoot = new File(work, "boot-linked.bin"), staged = new File(work, "libspideraot.so");
        SpiderAotImage.copyForCompiler(boot, patches, selectedBoot);
        File entries = new File(work, "entries.txt");
        NavigableSet<Long> discovered = SpiderAotEntries.forImage(selectedBoot, reported);
        Files.writeString(entries.toPath(), SpiderAotEntries.compilerEntries(discovered), StandardCharsets.US_ASCII);
        for (String name : BUNDLE) {
            try (InputStream source = context.getAssets().open("spider-aot/bundle/" + name)) {
                Files.copy(source, new File(bundle, name).toPath(), StandardCopyOption.REPLACE_EXISTING);
            }
        }

        // The compiler reads the game path for ELF/SFO metadata and writes only to its private work folder.
        ProcessBuilder command = new ProcessBuilder(compiler(context).getAbsolutePath(),
                "--boot", selectedBoot.getAbsolutePath(), "--game-dir", game.getAbsolutePath(),
                "--bundle-dir", bundle.getAbsolutePath(), "--so", staged.getAbsolutePath(),
                "--stats", new File(dir, "compile-stats.txt").getAbsolutePath(),
                "--target", "aarch64", "--host", "armv8.2", "--jobs", "2", "--shards", "128",
                "--resume-entries", "--no-callee-saved", "-O2", "--no-nice",
                "--progress", "--resume", "--clean-work").directory(work).redirectErrorStream(true);
        if (!discovered.isEmpty()) {
            command.command().addAll(List.of("--extra-entries", entries.getAbsolutePath(),
                    "--granular-funcs", entries.getAbsolutePath()));
        }
        command.environment().put("TMPDIR", work.getAbsolutePath());
        File log = new File(dir, "compile.log");
        boolean done = false;
        String error = "";
        long lastProgress = 0;
        Process proc = command.start();
        try (BufferedReader output = new BufferedReader(new InputStreamReader(proc.getInputStream(), StandardCharsets.UTF_8));
             Writer logWriter = Files.newBufferedWriter(log.toPath(), StandardCharsets.UTF_8)) {
            for (String line; (line = output.readLine()) != null;) {
                logWriter.write(line);
                logWriter.write('\n');
                if (line.equals("BBR-DONE 0")) done = true;
                else if (line.startsWith("BBR-ERROR ")) error = line.substring(10);
                else if (line.startsWith("BBR-PROGRESS ") && SystemClock.elapsedRealtime() - lastProgress >= 700) {
                    status.accept(line.substring(13));
                    lastProgress = SystemClock.elapsedRealtime();
                }
            }
            int code = proc.waitFor();
            if (code != 0 || !done || !isArm64Library(staged)) {
                throw new IOException("bb-recomp " + code + (error.isEmpty() ? "" : " · " + error));
            }
        } finally {
            if (proc.isAlive()) proc.destroy();
        }
        if (!staged.setReadOnly()) throw new IOException("Cannot protect the compiled ARM64 library");
        File nextKey = new File(dir, "profile.next");
        Files.write(nextKey.toPath(), nextProfile, StandardCharsets.US_ASCII);
        // If publication is interrupted between the two renames, the next launch rebuilds
        // instead of accepting a stale marker for a different executable or preset.
        Files.deleteIfExists(cacheKey.toPath());
        Files.move(staged.toPath(), lib.toPath(), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
        Files.move(nextKey.toPath(), cacheKey.toPath(), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
        Files.deleteIfExists(selectedBoot.toPath());
    }

    private static boolean isArm64Library(File file) throws IOException {
        if (!file.isFile() || file.length() < 64) return false;
        try (RandomAccessFile elf = new RandomAccessFile(file, "r")) {
            if (elf.readInt() != 0x7f454c46 || elf.readUnsignedShort() != 0x0201) return false;
            elf.seek(16);
            return elf.readUnsignedShort() == 0x0300 && elf.readUnsignedShort() == 0xb700;
        }
    }
}
