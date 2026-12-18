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
    static final List<Integer> LEVELS = List.of(4096,2048,0,16384);

    static byte[] recipe(File executable, File boot, int width, int height, boolean fps60,
                         Set<PatchRecipe.EldenEffect> effects, int limit, List<String> included) {
        if (!LEVELS.contains(limit)) {
            PatchRecipe.eldenFailure = "Invalid grass instance limit";
            return null;
        }
        EnumSet<PatchRecipe.EldenEffect> selected = EnumSet.noneOf(PatchRecipe.EldenEffect.class);
        selected.addAll(effects);
        selected.remove(PatchRecipe.EldenEffect.GRASS_LIMIT);
        if (limit == 16384)
            return PatchRecipe.eldenRing(executable, boot, width, height, fps60, selected, included);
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
        if (limit == 16384 || !LEVELS.contains(limit) || patch.length < 45) return false;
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
            if (offset == 0x01f04054L - base) {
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
