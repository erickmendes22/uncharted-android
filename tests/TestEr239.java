package dev.unchartedg2.game;
import java.nio.*;
import java.nio.file.*;
import java.io.*;
import java.util.zip.*;
import java.nio.charset.StandardCharsets;
public class TestEr239 {
 static void pkg(File file,String category,String version)throws Exception {
  pkg(file,category,version,"CUSA18723","CUSA18723");
 }
 static void pkg(File file,String category,String version,String title,String sfoTitle)throws Exception {
  String id="EP0000-"+title+"_00-DLC0000000000001";
  byte[] data=new byte[1024];
  ByteBuffer b=ByteBuffer.wrap(data);
  b.putInt(0,0x7f434e54).putInt(16,1).putInt(24,128).putInt(128,4096).putInt(144,256).putInt(148,768);
  b.position(64);b.put(id.getBytes(StandardCharsets.US_ASCII));
  b.order(ByteOrder.LITTLE_ENDIAN);
  b.putInt(256,0x46535000).putInt(264,96).putInt(268,192).putInt(272,4);
  String[] keys={"CATEGORY","TITLE_ID","CONTENT_ID","APP_VER"},vals={category,sfoTitle,id,version};
  for(int i=0;i<4;i++){
   int p=276+16*i;
   b.putShort(p,(short)(i*20)).putShort(p+2,(short)0x204).putInt(p+4,vals[i].length()+1).putInt(p+12,i*64);
   b.position(352+i*20);b.put(keys[i].getBytes(StandardCharsets.US_ASCII));
   b.position(448+i*64);b.put(vals[i].getBytes(StandardCharsets.US_ASCII));
  }
  Files.write(file.toPath(),data);
 }
 interface Test {void run()throws Exception;}
 static void reject(Test t)throws Exception {try{t.run();throw new AssertionError();}catch(IOException ok){}}
 public static void main(String[] args)throws Exception{
  File tmp=Files.createTempDirectory("er239").toFile();
  try{
   File f=new File(tmp,"test.pkg");
   for (String suffix:new String[]{"18581","18723","28527","28863"}){
    String title="CUSA"+suffix;
    assert EldenFiles.supportedTitle(title);
    for(String profile:EldenFiles.PROFILES){
     assert EldenFiles.profile(profile+"/1/"+title+"/slot").equals(profile);
     assert EldenFiles.profile(profile+"/1/"+title+".memory/file").equals(profile);
    }
    pkg(f,"gd","01.00",title,title);
    assert new EldenPackage(f,false,false).id.equals(title);
    pkg(f,"gp","01.17",title,title);
    EldenPackage regional=new EldenPackage(f,true,false);
    assert regional.id.equals(title) && regional.matchesInstalled(tmp,title);
    assert !regional.matchesInstalled(tmp,title.equals("CUSA28863")?"CUSA18723":"CUSA28863");
    assert !regional.matchesInstalled(tmp,null);
    pkg(f,"ac","01.00",title,title);
    assert new EldenPackage(f,true,true).id.equals(title);
    pkg(f,"gp","01.17",title,title.equals("CUSA18723")?"CUSA18581":"CUSA18723");
    reject(()->new EldenPackage(f,true,false));
   }
   for(String bad:new String[]{null,"CUSA00000","CUSA18723x","cusa18723","CUSA31066/../x"})
    assert !EldenFiles.supportedTitle(bad);
   pkg(f,"gd","01.00","CUSA00000","CUSA00000");
   reject(()->new EldenPackage(f,false,false));
   System.out.println("PASS 4 regional IDs, base/update/add-on, both save profiles, mismatched IDs rejected");
   pkg(f,"gd","01.00");assert new EldenPackage(f,false,false).id.equals("CUSA18723");
   File game=new File(tmp,"CUSA18723");
   EldenPackage base=new EldenPackage(f,false,false);
   reject(()->base.install(tmp,(out,force)->{
      assert !force&&out.equals(game);
      throw new IOException("interrupted");
   }));
   assert new File(game,".er-incomplete").isFile();
   base.install(tmp,(out,force)->{
      assert force&&out.equals(game);
      assert new File(out,"sce_sys").mkdir();
      Files.write(new File(out,"sce_sys/param.sfo").toPath(),new byte[]{1});
      Files.write(new File(out,"eboot.bin").toPath(),new byte[]{2});
   });
   reject(()->base.install(tmp,(out,force)->{throw new AssertionError();}));
   reject(()->new EldenPackage(f,true,false));
   pkg(f,"gp","01.17");assert new EldenPackage(f,true,false).version.equals("01.17");
   EldenPackage patch=new EldenPackage(f,true,false);
   Path link=new File(game,"outside").toPath();
   Files.createSymbolicLink(link,tmp.toPath());
   reject(()->patch.install(game,(out,force)->{throw new AssertionError();}));
   Files.delete(link);
   reject(()->patch.install(game,(out,force)->{throw new IOException("interrupted");}));
   assert patch.resume(game)&&!base.resume(game);
   assert patch.matchesInstalled(game,null) && patch.matchesInstalled(game,"CUSA18723");
   assert !patch.matchesInstalled(game,"CUSA28863");
   System.out.println("PASS CUSA18723 update rejected for CUSA28863 even with resume marker");
   patch.install(game,(out,force)->{
      assert force&&out.equals(game);
      Files.write(new File(out,"eboot.bin").toPath(),new byte[]{4});
   });
   assert Files.readAllBytes(new File(game,"eboot.bin").toPath())[0]==4;
   pkg(f,"gp","01.16");reject(()->new EldenPackage(f,true,false));
   pkg(f,"ac","");assert new EldenPackage(f,true,true).label.equals("DLC0000000000001");
   new EldenPackage(f,true,true).install(game,(out,force)->{
      assert !force&&out.equals(new File(game,"addcont/DLC0000000000001"));
      assert new File(out,"sce_sys").mkdir();
      Files.write(new File(out,"sce_sys/param.sfo").toPath(),new byte[]{1});
   });
   assert !new File(game,".er-incomplete").exists();
   reject(()->new EldenPackage(f,false,false));
   File user=new File(tmp,"user"),backup=new File(tmp,"backup");
   String rel="/1/CUSA18723/slot/data.bin";
   for(String p:EldenFiles.PROFILES){
    File s=new File(user,p+rel);s.getParentFile().mkdirs();Files.write(s.toPath(),p.getBytes());
   }
   ByteArrayOutputStream zip=new ByteArrayOutputStream();
   EldenFiles.export(user,zip);
   File other=new File(user,"savedata/2/CUSA18723/saved.bin");
   other.getParentFile().mkdirs();Files.write(other.toPath(),new byte[]{9});
   File save=new File(user,"savedata"+rel);
   Files.write(save.toPath(),new byte[]{3});
   EldenFiles.restore(user,new ByteArrayInputStream(zip.toByteArray()),backup);
   assert Files.readAllBytes(other.toPath())[0]==9;
   assert Files.readAllBytes(new File(backup,"savedata"+rel).toPath())[0]==3;
   for(String p:EldenFiles.PROFILES)assert new String(Files.readAllBytes(new File(user,p+rel).toPath())).equals(p);
   for(String bad:new String[]{"../a","savedata/1/CUSA18723/../../x","savedata/1/CUSA12345/a","/savedata/1/CUSA18723/x","savedata/1/CUSA18723/slot\\x"}){
    reject(()->EldenFiles.profile(bad));
   }
   reject(()->EldenFiles.restore(user,new ByteArrayInputStream(new byte[]{1}),new File(tmp,"bad")));
   assert new String(Files.readAllBytes(save.toPath())).equals("savedata");
   System.out.println("PASS base, update, DLC, invalid version, two save profiles, backup and invalid ZIP");
  }finally{EldenFiles.remove(tmp);}
 }
}
