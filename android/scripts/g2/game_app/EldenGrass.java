// SPDX-License-Identifier: GPL-2.0-or-later
package dev.unchartedg2.game;

import java.io.File;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.EnumSet;
import java.util.List;
import java.util.Set;

/** Parameterize the verified grass recipe. Never edit the executable or the boot file. */
final class EldenGrass {
    static final List<Integer> LEVELS = List.of(4096,2048);
    static int normalize(int saved) { return saved == 2048 ? 2048 : 4096; }

    // Run before saving the preparation stamp. Probe every patch location,
    // including the optional effects, without applying the probe to the game.
    static String verifyPrepared(File executable, File output) {
        File boot = new File(output, "boot-linked.bin");
        File content = new File(output, "content.bin");
        try (java.io.RandomAccessFile f = new java.io.RandomAccessFile(boot, "r");
             java.io.RandomAccessFile c = new java.io.RandomAccessFile(content, "r")) {
            PatchRecipe.eldenFailure = "Incomplete Elden Ring preparation";
            if (f.readLong() != 0x424250524f424535L || c.length() != 28 ||
                c.readLong() != 0x4242434f4e543031L) return null;
            f.seek(96);
            if (Long.reverseBytes(f.readLong()) != 3) return null;
        } catch (java.io.IOException failure) {
            PatchRecipe.eldenFailure = failure.toString();
            return null;
        }
        List<String> labels = new ArrayList<>();
        if (recipe(executable, boot, 1280, 720, true,
                   EnumSet.allOf(PatchRecipe.EldenEffect.class), 4096, labels) == null) return null;
        return labels.get(0);
    }

    static byte[] recipe(File executable, File boot, int width, int height, boolean fps60,
                         Set<PatchRecipe.EldenEffect> effects, int limit, List<String> included) {
        if (!LEVELS.contains(limit)) {
            PatchRecipe.eldenFailure = "Invalid grass instance limit";
            return null;
        }
        EnumSet<PatchRecipe.EldenEffect> selected = EnumSet.noneOf(PatchRecipe.EldenEffect.class);
        selected.addAll(effects);
        selected.remove(PatchRecipe.EldenEffect.GRASS_LIMIT);
        selected.add(PatchRecipe.EldenEffect.GRASS_LIMIT);
        List<String> verified = new ArrayList<>();
        // Let the existing recipe verify the executable, source bytes, ranges and overlap.
        byte[] patch = PatchRecipe.eldenRing(executable, boot, width, height, fps60, selected, verified);
        if (patch == null) return null;
        if (!verified.remove(PatchRecipe.EldenEffect.GRASS_LIMIT.label) || !setLimit(patch, limit)) {
            PatchRecipe.eldenFailure = "Incompatible grass patch recipe";
            return null;
        }
        included.addAll(verified);
        included.add("Grass instances " + limit);
        return patch;
    }

    static boolean setLimit(byte[] patch, int limit) {
        if (!LEVELS.contains(limit) || patch.length < 45) return false;
        ByteBuffer b = ByteBuffer.wrap(patch).order(ByteOrder.LITTLE_ENDIAN);
        if (b.getLong(0) != 0x3248435441504242L) return false; // BBPATCH2
        long base = b.getLong(8), count = b.getLong(16);
        if (base != 0x400000 || count < 1 || count > (patch.length - 24) / 17) return false;
        int operand = -1;
        b.position(24);
        for (long i = 0; i < count; ++i) {
            if (b.remaining() < 16) return false;
            long offset = b.getLong(), length = b.getLong();
            if (length < 1 || length > b.remaining()) return false;
            if (offset == PatchRecipe.GRASS_100 - base || offset == PatchRecipe.GRASS_117 - base) {
                if (operand >= 0 || length != 5 || b.get(b.position()) != (byte)0xb8 ||
                    b.getInt(b.position()+1) != 2048) return false;
                operand = b.position()+1;
            }
            b.position(b.position() + (int)length);
        }
        if (operand < 0 || b.hasRemaining()) return false;
        b.putInt(operand, limit);
        return true;
    }
}
