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
import java.util.ArrayList;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.NavigableSet;
import java.util.function.Consumer;

/** Build and cache ARM64 code locally from the exact prepared game and selected patches. */
final class SpiderAot {
    private static final String FORMAT = "bb-recomp-1.3.0/armv8.2/O2/resume/no-callee-saved/no-tso";
    private static final String ENTRY_FORMAT = "bounded-switch-entries-v2/maskmov-v2/recipe-overlays-v1";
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
    static String repairPath(Context context) throws IOException {
        File dir = root(context);
        List<String> profile = readProfile(new File(dir, "profile.txt"));
        return !profile.isEmpty() && profile.get(0).matches("[0-9a-f]{64}")
                ? repairFolder(dir,profile.get(0)).getAbsolutePath() : "";
    }
    private static File repairFolder(File dir, String profile) {
        return new File(new File(dir, "repairs"), profile);
    }
    private static File compiler(Context context) {
        return new File(context.getApplicationInfo().nativeLibraryDir, "libbbrecomp.so");
    }
    static boolean available(Context context) { return compiler(context).isFile(); }

    static void compile(Context context, File game, File boot, byte[] patches, byte[] baselinePatches,
                        Consumer<String> status)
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
        String profile = PatchRecipe.hex(sha.digest(baselinePatches));
        String recipe = PatchRecipe.hex(sha.digest(patches));
        List<String> active = readProfile(cacheKey);
        File misses = profileMissLog(dir, profile);
        NavigableSet<Long> reported = SpiderAotEntries.reported(misses, false);
        SpiderAotEntries.addKnownEntries(profile, reported);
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
        sha.update(recipe.getBytes(StandardCharsets.US_ASCII));
        String entryKey = PatchRecipe.hex(sha.digest(
                SpiderAotEntries.compilerEntries(reported).getBytes(StandardCharsets.US_ASCII)));
        List<String> nextProfile = List.of(profile, entryKey);
        boolean reuse = !active.isEmpty() && profile.equals(active.get(0)) && isArm64Library(lib);
        File repairs = repairFolder(dir, profile);
        List<HookPart> hookParts = new ArrayList<>();
        if (matchesBoot(boot, 0x128dcca, 0x12, 0x3687bc3efce4b69dL)) {
            addMissingHookParts(hookParts, repairs, RENDER_WAKE);
        }
        if (matchesBoot(boot, 0x13a7a10, 0x12, 0x30e6cc9b42ed0465L)) {
            addMissingHookParts(hookParts, repairs, STREAM_WAIT);
        }
        if (matchesBoot(boot, 0x1549560, 0x161, 0xc5dcb510ed60f742L)) {
            // Keep an exact compiled fallback for capacity changes and callbacks.
            addMissingHookParts(hookParts, repairs, new HookPart("arena-v1", "0x1549560",
                    "hook 0x154959e 4 regs\n"));
        }
        boolean current = reuse && active.equals(nextProfile);
        if (current && hookParts.isEmpty()) return;

        File selectedBoot = new File(work, "boot-linked.bin");
        SpiderAotImage.copyForCompiler(boot, baselinePatches, selectedBoot);
        for (String name : BUNDLE) {
            File target = new File(bundle, name);
            if (target.isFile()) continue;
            try (InputStream source = context.getAssets().open("spider-aot/bundle/" + name)) {
                File stagedBundle = new File(bundle, name + ".next");
                Files.copy(source, stagedBundle.toPath(), StandardCopyOption.REPLACE_EXISTING);
                Files.move(stagedBundle.toPath(), target.toPath(), StandardCopyOption.ATOMIC_MOVE);
            }
        }

        File nextKey = new File(dir, "profile.next");
        try {
            Files.createDirectories(repairs.toPath());
            if (current) {
                compileHookParts(context, game, selectedBoot, bundle, work, repairs, hookParts, status);
                return;
            }
            var scan = SpiderAotEntries.scan(selectedBoot, reported);
            NavigableSet<Long> discovered = scan.entries;
            if (reuse) {
                // A new miss changes only the repair set. The large base library is left in place.
                File entries = new File(work,"repair-entries.txt");
                Files.writeString(entries.toPath(),SpiderAotEntries.compilerEntries(discovered),
                        StandardCharsets.US_ASCII);
                reported.retainAll(discovered);
                for (var targets : scan.repairs) {
                    long first = targets.first();
                    compileRepair(context, game, selectedBoot, bundle, work, repairs, entries, first,
                            targets, "switch-" + Long.toHexString(first), status);
                    reported.removeAll(targets);
                }
                for (long offset : reported) {
                    compileRepair(context, game, selectedBoot, bundle, work, repairs, entries, offset,
                            List.of(offset), Long.toHexString(offset), status);
                }
            } else {
                File staged = new File(work, "libspideraot.so");
                List<String> options = new ArrayList<>(List.of("--jobs", "2", "--shards", "128", "--resume"));
                if (!discovered.isEmpty()) {
                    File entries = new File(work, "entries.txt");
                    Files.writeString(entries.toPath(), SpiderAotEntries.compilerEntries(discovered),
                            StandardCharsets.US_ASCII);
                    options.addAll(List.of("--extra-entries", entries.getAbsolutePath(),
                            "--granular-funcs", entries.getAbsolutePath()));
                }
                runCompiler(context,game,selectedBoot,bundle,staged,options,false,
                        new File(dir,"compile.log"),status);
                // A marker can only name the library published for this executable and patch set.
                Files.deleteIfExists(cacheKey.toPath());
                publish(staged,lib);
                // Keep the completed base reusable if a repair build is interrupted.
                Files.write(nextKey.toPath(), List.of(profile), StandardCharsets.US_ASCII);
                Files.move(nextKey.toPath(), cacheKey.toPath(), StandardCopyOption.ATOMIC_MOVE,
                        StandardCopyOption.REPLACE_EXISTING);
            }
            compileMaskMovRepairs(context, game, selectedBoot, bundle, work, repairs, lib, status);
            if (!Arrays.equals(baselinePatches, patches)) {
                File patchedBoot = new File(work, "patched-boot-linked.bin");
                try {
                    SpiderAotImage.copyForCompiler(boot, patches, patchedBoot);
                    var changed = SpiderAotUnits.changedFunctions(lib, selectedBoot, patchedBoot,
                            baselinePatches, patches);
                    File entries = new File(work, "recipe-entries.txt");
                    Files.writeString(entries.toPath(), SpiderAotEntries.compilerEntries(
                            SpiderAotEntries.scan(patchedBoot, reported).entries), StandardCharsets.US_ASCII);
                    for (long address : changed) {
                        compileRepair(context, game, patchedBoot, bundle, work, repairs, entries,
                                address, List.of(address),
                                "recipe-" + Long.toHexString(address) + "-" + recipe, status);
                    }
                } finally {
                    Files.deleteIfExists(patchedBoot.toPath());
                }
            }
            compileHookParts(context, game, selectedBoot, bundle, work, repairs, hookParts, status);
            Files.write(nextKey.toPath(), nextProfile, StandardCharsets.US_ASCII);
            Files.move(nextKey.toPath(), cacheKey.toPath(), StandardCopyOption.ATOMIC_MOVE,
                    StandardCopyOption.REPLACE_EXISTING);
        } finally {
            Files.deleteIfExists(selectedBoot.toPath());
        }
    }

    private static boolean matchesBoot(File boot, long address, int length, long expected)
            throws IOException {
        try (RandomAccessFile image = new RandomAccessFile(boot, "r")) {
            if (image.length() < 112 || image.readLong() != 0x424250524f424535L) return false;
            long size = Long.reverseBytes(image.readLong());
            if (size <= 0 || size > image.length() - 112 || address + length > size) return false;
            image.seek(image.length() - size + address);
            long hash = 1469598103934665603L;
            for (int i = 0; i < length; ++i)
                hash = (hash ^ image.readUnsignedByte()) * 1099511628211L;
            return hash == expected;
        }
    }

    private static final class HookPart {
        final String name, function, hooks;

        HookPart(String name, String function, String hooks) {
            this.name = name;
            this.function = function;
            this.hooks = hooks;
        }

        File library(File folder) { return new File(folder, "part-" + name + ".so"); }
    }

    private static final HookPart RENDER_WAKE =
            new HookPart("render-wake-v1", "0x128d610", "hook 0x128dcd5 7 regs\n");
    private static final HookPart[] STREAM_WAIT = {
        new HookPart("stream-retry-v1", "0x13a79d0", "hook 0x13a7a10 3 regs\n"),
        new HookPart("stream-progress-v1", "0x13a73a0",
                     "hook 0x13a746b 4 regs\nhook 0x13a758b 4 regs\n"),
        new HookPart("stream-publish-v1", "0x13a7f30",
                     "hook 0x13a8077 3 regs\nhook 0x13a80c8 7 regs\n"),
    };

    private static void addMissingHookParts(List<HookPart> missing, File repairs, HookPart... parts)
            throws IOException {
        for (HookPart part : parts) {
            if (!isArm64Library(part.library(repairs))) missing.add(part);
        }
    }

    private static void compileHookParts(Context context, File game, File boot, File bundle,
                                         File work, File repairs, List<HookPart> parts,
                                         Consumer<String> status)
            throws InterruptedException {
        for (HookPart part : parts) {
            File staged = part.library(work);
            File catalog = new File(work, part.name + ".txt");
            File log = new File(work.getParentFile(), "repair-" + part.name + ".log");
            try {
                Files.deleteIfExists(staged.toPath());
                Files.writeString(catalog.toPath(), part.hooks, StandardCharsets.US_ASCII);
                runCompiler(context, game, boot, bundle, staged,
                        List.of("--func", part.function, "--variants", catalog.getAbsolutePath(),
                                "--jobs", "1", "--shards", "1"), true, log, status);
                publish(staged, part.library(repairs));
            } catch (IOException error) {
                android.util.Log.w("SpiderAot", "Optional AOT part unavailable: " + part.name, error);
            } finally {
                staged.delete();
            }
        }
    }

    private static void compileMaskMovRepairs(Context context, File game, File boot, File bundle,
                                               File work, File repairs, File library, Consumer<String> status)
            throws IOException, InterruptedException {
        for (var entry : SpiderAotUnits.catalogs(library, boot).entrySet()) {
            String address = Long.toHexString(entry.getKey());
            File installed = new File(repairs, "part-maskmov-v2-" + address + ".so");
            if (isArm64Library(installed)) continue;
            File staged = new File(work, installed.getName());
            File catalog = new File(work, "maskmov-" + address + ".txt");
            File extra = new File(work, "maskmov-entries-" + address + ".txt");
            File log = new File(work.getParentFile(), "repair-maskmov-" + address + ".log");
            Files.deleteIfExists(staged.toPath());
            Files.writeString(catalog.toPath(), entry.getValue(), StandardCharsets.US_ASCII);
            List<String> resumes = new ArrayList<>();
            try (RandomAccessFile image = new RandomAccessFile(boot, "rw")) {
                image.seek(8);
                long base = image.length() - Long.reverseBytes(image.readLong());
                var originals = new LinkedHashMap<Long, byte[]>();
                try {
                    for (String hook : entry.getValue().split("\n")) {
                        String[] fields = hook.split(" ");
                        long at = base + Long.decode(fields[1]);
                        int len = Integer.parseInt(fields[2]);
                        image.seek(at);
                        byte[] original = new byte[len];
                        image.readFully(original);
                        originals.put(at, original);
                        // Split the compiler's instruction stream here so it spills both AVX
                        // halves before the runtime implements the original instruction.
                        // Only the private compiler copy contains these breakpoints.
                        byte[] breakpoint = new byte[len];
                        Arrays.fill(breakpoint, (byte) 0x90);
                        breakpoint[0] = (byte) 0xcc;
                        image.seek(at);
                        image.write(breakpoint);
                        resumes.add(fields[5].substring("resume=".length()));
                    }
                    Files.write(extra.toPath(), resumes, StandardCharsets.US_ASCII);
                    runCompiler(context, game, boot, bundle, staged,
                            List.of("--func", "0x" + address, "--granular", "all",
                                    "--extra-entries", extra.getAbsolutePath(),
                                    "--check-entries", String.join(",", resumes),
                                    "--variants", catalog.getAbsolutePath(), "--jobs", "1", "--shards", "1"),
                            true, log, status);
                    publish(staged, installed);
                } finally {
                    for (var original : originals.entrySet()) {
                        image.seek(original.getKey());
                        image.write(original.getValue());
                    }
                    Files.deleteIfExists(staged.toPath());
                }
            }
        }
    }

    private static void compileRepair(Context context, File game, File boot, File bundle, File work,
                                      File repairs, File entries, long start, Iterable<Long> targets,
                                      String id, Consumer<String> status) throws IOException, InterruptedException {
        String name = "part-" + id + ".so";
        File installed = new File(repairs, name);
        if (isArm64Library(installed)) return;
        File staged = new File(work, name);
        Files.deleteIfExists(staged.toPath());
        List<String> checks = new ArrayList<>();
        for (long target : targets) checks.add("0x" + Long.toHexString(target));
        List<String> options = List.of("--func", "0x" + Long.toHexString(start), "--granular", "all",
                "--extra-entries", entries.getAbsolutePath(), "--check-entries", String.join(",", checks),
                "--jobs", "1", "--shards", "1");
        runCompiler(context, game, boot, bundle, staged, options, true,
                new File(work.getParentFile(), "repair-" + id + ".log"), status);
        publish(staged, installed);
    }

    private static void publish(File staged, File target) throws IOException {
        if (!staged.setReadOnly()) throw new IOException("Cannot protect the compiled ARM64 library");
        Files.move(staged.toPath(), target.toPath(), StandardCopyOption.ATOMIC_MOVE,
                StandardCopyOption.REPLACE_EXISTING);
    }

    private static void runCompiler(Context context, File game, File selectedBoot, File bundle,
                                    File staged, List<String> options, boolean repair, File log,
                                    Consumer<String> status) throws IOException, InterruptedException {
        File work = staged.getParentFile();
        List<String> args = new ArrayList<>(List.of(compiler(context).getAbsolutePath(),
                "--boot", selectedBoot.getAbsolutePath(), "--game-dir", game.getAbsolutePath(),
                "--bundle-dir", bundle.getAbsolutePath(), "--so", staged.getAbsolutePath(),
                "--target", "aarch64", "--host", "armv8.2", "--resume-entries", "--no-callee-saved",
                "-O2", "--no-nice", "--progress", "--clean-work"));
        args.addAll(options);
        ProcessBuilder command = new ProcessBuilder(args).directory(work).redirectErrorStream(true);
        command.environment().put("TMPDIR", work.getAbsolutePath());
        boolean done = false, clean = false;
        String error = "";
        long lastProgress = 0;
        Process proc = command.start();
        try (BufferedReader output = new BufferedReader(new InputStreamReader(proc.getInputStream(), StandardCharsets.UTF_8));
             Writer logWriter = Files.newBufferedWriter(log.toPath(), StandardCharsets.UTF_8)) {
            for (String line; (line = output.readLine()) != null;) {
                logWriter.write(line);
                logWriter.write('\n');
                if (line.equals("BBR-DONE 0")) done = true;
                else if (line.startsWith("units with bbr_trap (unsupported ops): 0 ")) clean = true;
                else if (line.startsWith("BBR-ERROR ")) error = line.substring(10);
                else if (line.startsWith("BBR-PROGRESS ") && SystemClock.elapsedRealtime() - lastProgress >= 700) {
                    status.accept(line.substring(13));
                    lastProgress = SystemClock.elapsedRealtime();
                }
            }
            int code = proc.waitFor();
            if (code != 0 || !done || !isArm64Library(staged))
                throw new IOException("bb-recomp " + code + (error.isEmpty() ? "" : " · " + error));
            if (repair && !clean) throw new IOException("The repaired function contains unsupported instructions");
        } finally {
            if (proc.isAlive()) proc.destroy();
        }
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
