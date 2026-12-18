package dev.unchartedg2.game;

import java.io.*;
import java.nio.file.*;
import java.util.*;
import java.util.zip.*;

/** All work happens in a fresh directory on the same volume as the destination. */
final class EldenFiles {
    static final String[] PROFILES={"savedata","savedata-gr100"};
    // Only supported regional IDs, shared by folder, PKG and save checks.
    // Recognition never replaces SELF or original patch byte verification.
    static final String TITLE="CUSA(?:18581|18723|28527|28863)";
    static boolean supportedTitle(String id){return id!=null && id.matches(TITLE);}
    static void check(boolean ok,String why)throws IOException { if(!ok)throw new IOException(why); }
    static File[] children(File dir)throws IOException {
        File[] files=dir.listFiles();
        check(files!=null,"Cannot read "+dir);
        return files;
    }
    static void remove(File file)throws IOException {
        if(!Files.isSymbolicLink(file.toPath()) && file.isDirectory())
            for(File child:children(file))remove(child);
        Files.deleteIfExists(file.toPath());
    }
    private static void move(File a,File b)throws IOException {
        if(!b.getParentFile().isDirectory())Files.createDirectories(b.getParentFile().toPath());
        Files.move(a.toPath(),b.toPath());
    }
    // Replace only profiles present in the validated save archive.
    static void commit(File stage,File dest,File backup)throws IOException {
        Deque<File[]> undo=new ArrayDeque<>();
        try {
            merge(stage,dest,backup,undo,0);
        } catch(IOException|RuntimeException e) {
            for(File[] pair:undo)try { move(pair[0],pair[1]); }
            catch(Exception failure){ e.addSuppressed(failure); }
            if(e.getSuppressed().length!=0)throw new IOException("Recovery required: "+backup,e);
            throw e;
        }
    }
    private static void merge(File stage,File dest,File backup,Deque<File[]> undo,int depth)throws IOException {
        for(File src:children(stage)) {
            String name=src.getName();
            File to=new File(dest,name),old=new File(backup,name);
            check(!Files.isSymbolicLink(src.toPath())&&!Files.isSymbolicLink(to.toPath()),"Symbolic link");
            if(depth<2 && to.isDirectory()){
                merge(src,to,old,undo,depth+1);
                continue;
            }
            if(to.exists()){
                check(to.isDirectory()==src.isDirectory(),"Conflict: "+to);
                move(to,old);undo.push(new File[]{old,to});
            }
            move(src,to);undo.push(new File[]{to,src});
        }
    }
    static String profile(String path)throws IOException {
        check(path.length()<512 && path.indexOf('\\')<0 && path.indexOf(0)<0,"Invalid path");
        String[] parts=path.split("/",-1);
        check(parts.length>=3 && Arrays.asList(PROFILES).contains(parts[0])
            && parts[1].matches("[0-9]{1,10}") && parts[2].matches(TITLE+"(?:[.]memory)?"),"Invalid Elden Ring profile");
        for(String part:parts)check(!part.isEmpty()&&!part.equals(".")&&!part.equals(".."),"Invalid save path");
        return parts[0];
    }
    static void export(File user,OutputStream stream)throws IOException {
        try(ZipOutputStream zip=new ZipOutputStream(new BufferedOutputStream(stream))){
            int count=0;
            for(String profile:PROFILES){
                File dir=new File(user,profile);
                if(dir.isDirectory())count+=write(user,dir,zip);
            }
            check(count>0,"No Elden Ring saves");
            zip.setComment("Elden Ring Daedalus");
        }
    }
    private static int write(File user,File file,ZipOutputStream zip)throws IOException{
        check(!Files.isSymbolicLink(file.toPath()),"Symbolic link");
        if(file.isDirectory()){
            int n=0;
            for(File child:children(file))n+=write(user,child,zip);
            return n;
        }
        String name=user.toPath().relativize(file.toPath()).toString();
        profile(name);
        zip.putNextEntry(new ZipEntry(name));
        Files.copy(file.toPath(),zip);
        zip.closeEntry();
        return 1;
    }
    static void restore(File user,InputStream stream,File backup)throws IOException {
        Files.createDirectories(user.toPath());
        File temp=Files.createTempDirectory(user.toPath(),".restore-").toFile();
        try {
            File archive=new File(temp,"export.zip");
            File stage=new File(temp,"stage");
            check(stage.mkdir(),"Staging");
            byte[] buf=new byte[65536];
            long limit=1024L*1024*1024;
            try(OutputStream out=new FileOutputStream(archive)){
                for(int n;(n=stream.read(buf))!=-1;){
                    check((limit-=n)>=0,"ZIP too large");out.write(buf,0,n);
                }
            }
            try(ZipFile zip=new ZipFile(archive)){
                check(zip.size()>0&&zip.size()<=8192,"ZIP entries");
                long left=1024L*1024*1024;
                Set<String> seen=new HashSet<>();
                Enumeration<? extends ZipEntry> entries=zip.entries();
                while(entries.hasMoreElements()){
                    ZipEntry entry=entries.nextElement();
                    if(entry.isDirectory())continue;
                    String name=entry.getName();
                    profile(name);
                    File file=new File(stage,name);
                    check(seen.add(name.toLowerCase(Locale.ROOT))&&!file.exists(),"Duplicate save");
                    Files.createDirectories(file.getParentFile().toPath());
                    CRC32 crc=new CRC32();
                    try(InputStream in=zip.getInputStream(entry); OutputStream out=new FileOutputStream(file)){
                        for(int n;(n=in.read(buf))!=-1;){
                            check((left-=n)>=0,"Save size");
                            crc.update(buf,0,n);out.write(buf,0,n);
                        }
                    }
                    check(entry.getSize()==file.length()&&entry.getCrc()==crc.getValue(),"CRC");
                }
                check(!seen.isEmpty(),"No saves");
            }
            check(backup.mkdir(),"Backup failed");
            commit(stage,user,backup);
        } finally { remove(temp); }
    }
}
