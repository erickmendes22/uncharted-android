package dev.unchartedg2.game;
import java.io.*;
import java.nio.*;
import java.nio.file.*;
import java.util.*;

public class TestElden234 {
    static byte[] patch() {
        return ByteBuffer.allocate(45).order(ByteOrder.LITTLE_ENDIAN)
            .put("BBPATCH2".getBytes(java.nio.charset.StandardCharsets.US_ASCII))
            .putLong(0x400000).putLong(1).putLong(0x01f04054-0x400000).putLong(5)
            .put((byte)0xb8).putInt(2048).array();
    }
    static void reject(File dir,String name) throws Exception {
        try { EldenDriver.validate(dir,name); throw new AssertionError(name); }
        catch (IOException expected) {}
    }
    public static void main(String[] args) throws Exception {
        if(!EldenGrass.LEVELS.equals(List.of(4096,2048))) throw new AssertionError();
        for(int n:new int[]{4096,2048}) {
            byte[] p=patch();
            if(!EldenGrass.setLimit(p,n)||ByteBuffer.wrap(p).order(ByteOrder.LITTLE_ENDIAN).getInt(41)!=n||
               !Arrays.equals(Arrays.copyOf(p,41),Arrays.copyOf(patch(),41))) throw new AssertionError();
        }
        for(int n:new int[]{-1,0,1,16384,8192}) if(EldenGrass.setLimit(patch(),n)) throw new AssertionError();
        for(int n:new int[]{-1,0,16384,4096,8192,2048})
            if (EldenGrass.normalize(n)!=(n==2048 ? 2048 : 4096)) throw new AssertionError();
        for(int i:new int[]{0,8,16,24,32,40,41}){
            byte[] p=patch(); p[i]^=1;
            if(EldenGrass.setLimit(p,4096)) throw new AssertionError(i);
        }
        for(int len=0;len<45;len++) if(EldenGrass.setLimit(Arrays.copyOf(patch(),len),2048)) throw new AssertionError();
        File dir=Files.createTempDirectory("er-driver").toFile();
        File lib=new File(dir,"libvulkan_freedreno.so");
        byte[] h={127,'E','L','F',2,1,1,0,0,0,0,0,0,0,0,0,3,0,(byte)183,0};
        Files.write(lib.toPath(),Arrays.copyOf(h,64));
        EldenDriver.validate(dir,lib.getName());
        for(String n:new String[]{"../lib.so","/lib.so","missing.so","lib.so\nBAD=1","meta.json"}) reject(dir,n);
        h[18]=62;Files.write(lib.toPath(),Arrays.copyOf(h,64));reject(dir,lib.getName());
        Files.delete(lib.toPath());Files.delete(dir.toPath());
        for(String path:args) {
            File pkg=new File(path);
            EldenDriver.validate(pkg.getParentFile(),pkg.getName());
        }
        System.out.println("PASS grass patch operands and ARM64 driver validation");
    }
}
