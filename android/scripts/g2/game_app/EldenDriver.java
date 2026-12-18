// SPDX-License-Identifier: GPL-2.0-or-later
package dev.unchartedg2.game;

import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;

/** Driver ZIPs use one flat directory. Never pass arbitrary paths to the loader. */
final class EldenDriver {
    private EldenDriver() {}
    static void validate(File dir, String library) throws IOException {
        if (!library.matches("[A-Za-z0-9_+.-]+[.]so") || library.startsWith("."))
            throw new IOException("Invalid Vulkan library name");
        File f = new File(dir,library);
        if (!dir.getCanonicalFile().equals(f.getCanonicalFile().getParentFile()) || !f.isFile())
            throw new IOException("Missing Vulkan library");
        try (RandomAccessFile in = new RandomAccessFile(f,"r")) {
            byte[] h = new byte[64];
            in.readFully(h);
            if (h[0]!=127 || h[1]!='E' || h[2]!='L' || h[3]!='F' || h[4]!=2 || h[5]!=1 ||
                    h[6]!=1 || h[16]!=3 || h[17]!=0 || (h[18]&255)!=183 || h[19]!=0)
                throw new IOException("Expected an ARM64 Android shared library");
        }
    }
}
