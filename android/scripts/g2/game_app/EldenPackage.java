package dev.unchartedg2.game;

import java.io.*;
import java.nio.*;
import java.nio.charset.StandardCharsets;
import java.util.*;
import java.util.regex.*;
import static dev.unchartedg2.game.EldenFiles.check;

final class EldenPackage {
    final String id,label,version;
    private final boolean update,dlc;
    EldenPackage(File pkg,boolean update,boolean dlc)throws IOException {
        this.update=update;this.dlc=dlc;
        try(RandomAccessFile file=new RandomAccessFile(pkg,"r")){
            check(file.readInt()==0x7f434e54,"PKG PS4");
            file.seek(16);
            int count=file.readInt();
            file.seek(24);
            long table=Integer.toUnsignedLong(file.readInt());
            check(count>0&&count<=65536&&table+32L*count<=file.length(),"PKG table");
            file.seek(64);
            byte[] cid=new byte[36];file.readFully(cid);
            String full=new String(cid,StandardCharsets.US_ASCII);
            Matcher m=Pattern.compile("[A-Z]{2}[0-9]{4}-("+EldenFiles.TITLE+")_[0-9]{2}-([A-Z0-9_]{16})").matcher(full);
            check(m.matches(),"Elden Ring CONTENT_ID");
            id=m.group(1);label=m.group(2);
            for(int i=0;i<count;i++){
                file.seek(table+32L*i);
                if(file.readInt()!=0x1000)continue;
                file.skipBytes(12);
                long offset=Integer.toUnsignedLong(file.readInt());
                int size=file.readInt();
                check(size>=20&&size<=1048576&&offset+size<=file.length(),"PARAM.SFO");
                byte[] data=new byte[size];
                file.seek(offset);file.readFully(data);
                Map<String,String> fields=metadata(data);
                check(id.equals(fields.getOrDefault("TITLE_ID",dlc?id:""))&&
                      full.equals(fields.getOrDefault("CONTENT_ID",dlc?"":full)),"TITLE_ID / CONTENT_ID");
                check((dlc?"ac":update?"gp":"gd").equals(fields.get("CATEGORY")),"CATEGORY: "+fields.get("CATEGORY"));
                version=fields.getOrDefault("APP_VER","");
                check(dlc||(update?"01.17":"01.00").equals(version),"APP_VER: "+version+" (01.00 / 01.17)");
                return;
            }
            throw new IOException("PARAM.SFO");
        }
    }
    private String signature(){
        return id+"-"+label+"-"+(dlc?"ac":update?"gp":"gd")+"-"+version;
    }
    boolean resume(File target)throws IOException{
        File marker=new File(target,".er-incomplete");
        return !java.nio.file.Files.isSymbolicLink(marker.toPath())&&marker.isFile()&&
            marker.length()==signature().length()&&Arrays.equals(java.nio.file.Files.readAllBytes(marker.toPath()),
                signature().getBytes(StandardCharsets.US_ASCII));
    }
    boolean matchesInstalled(File target,String installed)throws IOException{
        // A resume marker can recover an interrupted SFO write. Never let
        // it override a readable TITLE_ID belonging to another region.
        if(installed!=null&&!installed.isEmpty())return id.equals(installed);
        return update&&!dlc&&resume(target);
    }
    interface Extractor {void extract(File folder,boolean force)throws Exception;}
    File install(File dest,Extractor extractor)throws Exception {
        File target=dest;
        if(dlc){
            File root=new File(dest,"addcont");
            check(!java.nio.file.Files.isSymbolicLink(root.toPath()),"addcont");
            java.nio.file.Files.createDirectories(root.toPath());
            target=new File(root,label);
            check(target.exists()||EldenFiles.children(root).length<16,"DLC limit");
        }else if(!update)target=new File(dest,id);
        File marker=new File(target,".er-incomplete");
        check(!java.nio.file.Files.isSymbolicLink(target.toPath())&&
              !java.nio.file.Files.isSymbolicLink(marker.toPath()),"PKG link");
        String signature=signature();
        boolean retry=resume(target);
        if(retry || update&&!dlc){
            try(java.util.stream.Stream<java.nio.file.Path> entries=java.nio.file.Files.walk(target.toPath())){
                check(!entries.anyMatch(java.nio.file.Files::isSymbolicLink),"Symbolic link in destination");
            }
        }
        if(!retry){
            if(!update||dlc)check(target.mkdir(),"Destination exists or cannot be created: "+target);
            check(marker.createNewFile(),"PKG marker");
            try(FileOutputStream out=new FileOutputStream(marker)){out.write(signature.getBytes(StandardCharsets.US_ASCII));}
        }
        extractor.extract(target,retry||(update&&!dlc));
        check(new File(target,"sce_sys/param.sfo").length()>0,"PARAM.SFO");
        if(!dlc)check(new File(target,"eboot.bin").length()>0,"eboot.bin");
        check(marker.delete(),"PKG marker");
        return target;
    }
    private static Map<String,String> metadata(byte[] data)throws IOException {
        ByteBuffer b=ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN);
        check(b.getInt(0)==0x46535000,"PARAM.SFO");
        int keys=b.getInt(8),values=b.getInt(12),count=b.getInt(16);
        check(count>0&&20+16L*count<=keys&&keys<values&&values<data.length,"SFO table");
        Map<String,String> fields=new HashMap<>();
        for(int i=0;i<count;i++){
            int pos=20+16*i;
            if(b.getShort(pos+2)!=0x204)continue;
            int k=keys+Short.toUnsignedInt(b.getShort(pos)),v=values+b.getInt(pos+12),n=b.getInt(pos+4);
            check(k<values&&v>=values&&n>0&&v+n*1L<=data.length,"SFO bounds");
            int end=k;while(end<values&&data[end]!=0)end++;
            check(end<values,"SFO key");
            String name=new String(data,k,end-k,StandardCharsets.UTF_8);
            end=v;while(end<v+n&&data[end]!=0)end++;
            check(fields.put(name,new String(data,v,end-v,StandardCharsets.UTF_8))==null,"Duplicate SFO key");
        }
        return fields;
    }
}
