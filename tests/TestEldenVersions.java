package dev.unchartedg2.game;

import java.io.*;
import java.lang.reflect.Method;
import java.nio.*;
import java.util.*;
import dev.unchartedg2.game.PatchRecipe.EldenEffect;

/** Host test. Arguments are local files only, never include them in the app. */
public class TestEldenVersions {
    static void check(boolean ok) {
        if (!ok) throw new AssertionError(PatchRecipe.eldenFailure);
    }
    static Map<Long,byte[]> unpack(byte[] patch, int n, int grass, boolean update) {
        ByteBuffer b=ByteBuffer.wrap(patch).order(ByteOrder.LITTLE_ENDIAN);
        check(b.getLong()==0x3248435441504242L && b.getLong()==0x400000 && b.getLong()==n);
        Map<Long,byte[]> entries=new TreeMap<>();
        for(int i=0;i<n;i++) {
            long start=b.getLong()+0x400000, size=b.getLong();
            check(size>0 && size<=b.remaining());
            for(Map.Entry<Long,byte[]> e:entries.entrySet())
                check(start+size<=e.getKey() || start>=e.getKey()+e.getValue().length);
            byte[] value=new byte[(int)size]; b.get(value); entries.put(start,value);
        }
        byte[] g=entries.get(update ? 0x1d11334L : 0x1f04054L);
        check(!b.hasRemaining() && g.length==5 && g[0]==(byte)0xb8 &&
              ByteBuffer.wrap(g).order(ByteOrder.LITTLE_ENDIAN).getInt(1)==grass);
        return entries;
    }
    public static void main(String[] args) throws Exception {
        Method recipe=PatchRecipe.class.getDeclaredMethod("preparedElden",boolean.class,File.class,
            int.class,int.class,boolean.class,Set.class,List.class);
        recipe.setAccessible(true);
        for(int version=0;version<2;version++) {
            boolean update=version==1;
            File self=new File(args[2*version]), boot=new File(args[2*version+1]);
            if (boot.getName().equals("boot-linked.bin")) {
                check(("Elden Ring "+(update?"Gr 1.17.0":"Gr 1.0.0")).equals(
                    EldenGrass.verifyPrepared(self,boot.getParentFile())));
                check(EldenGrass.verifyPrepared(new File(args[2*(1-version)]),boot.getParentFile())==null);
                System.out.println("PASS linked preparation "+(update?"Gr 1.17.0":"Gr 1.0.0"));
            }
            int count=0, full=0, bad=0;
            EnumSet<EldenEffect> all=EnumSet.allOf(EldenEffect.class);
            List<String> labels=new ArrayList<>();
            byte[] union=EldenGrass.recipe(self,boot,1280,720,true,all,4096,labels);
            check(union!=null && labels.contains("Elden Ring "+(update?"Gr 1.17.0":"Gr 1.0.0")));
            Map<Long,byte[]> expected=unpack(union,update?13:15,4096,update);
            for (String size:PatchRecipe.ELDEN_RESOLUTIONS) {
                String[] parts=size.split("x");
                int w=Integer.parseInt(parts[0]), h=Integer.parseInt(parts[1]);
                for(boolean fps:new boolean[]{false,true}) for(int grass:EldenGrass.LEVELS) {
                    for(int mask=0;mask<128;mask++) {
                        EnumSet<EldenEffect> effects=EnumSet.of(EldenEffect.GRASS_LIMIT);
                        for(int i=0;i<7;i++) if((mask&(1<<i))!=0) effects.add(EldenEffect.values()[i]);
                        byte[] patch=(byte[])recipe.invoke(null,update,boot,w,h,fps,effects,new ArrayList<String>());
                        check(patch!=null && EldenGrass.setLimit(patch,grass));
                        int n=1+Integer.bitCount(mask)+((mask&64)==0?0:2)+(w==1920?0:2)+(fps?(update?1:3):0);
                        Map<Long,byte[]> parsed=unpack(patch,n,grass,update);
                        check(expected.keySet().containsAll(parsed.keySet()));
                        long res=update?0x3e57cbcL:0x4258d4cL;
                        check(parsed.containsKey(res)==(w!=1920));
                        if(w!=1920) {
                            ByteBuffer d=ByteBuffer.wrap(parsed.get(res)).order(ByteOrder.LITTLE_ENDIAN);
                            check(d.getInt()==w && d.getInt()==h);
                        }
                        check(parsed.containsKey(update?0x1ef0163L:0x2021e32L)==fps);
                        if(mask==15 || mask==0) {
                            check(Arrays.equals(patch,EldenGrass.recipe(self,boot,w,h,fps,effects,grass,new ArrayList<>())));
                            full++;
                        }
                        count++;
                    }
                }
            }
            check(EldenGrass.recipe(self,new File(args[2*(1-version)+1]),1280,720,true,all,4096,new ArrayList<>())==null);
            check(EldenGrass.recipe(boot,boot,1280,720,true,all,4096,new ArrayList<>())==null);
            // Copy just the original ranges to a disposable sparse fixture.
            File tmp=File.createTempFile("er-probe",".bin");
            try(RandomAccessFile copy=new RandomAccessFile(tmp,"rw"); RandomAccessFile src=new RandomAccessFile(boot,"r")){
                byte[] head=new byte[16];src.readFully(head);copy.write(head);copy.setLength(boot.length());
                long at=boot.length()-ByteBuffer.wrap(head).order(ByteOrder.LITTLE_ENDIAN).getLong(8);
                for(Map.Entry<Long,byte[]> e:expected.entrySet()){
                    long pos=at+e.getKey()-0x400000;
                    byte[] original=new byte[e.getValue().length];
                    src.seek(pos);src.readFully(original);copy.seek(pos);copy.write(original);
                }
                check(recipe.invoke(null,update,tmp,1280,720,true,all,new ArrayList<String>())!=null);
                for(Map.Entry<Long,byte[]> e:expected.entrySet()) for(int j=0;j<e.getValue().length;j++){
                    long pos=at+e.getKey()-0x400000+j;
                    copy.seek(pos);int v=copy.read();copy.seek(pos);copy.write(v^1);
                    check(recipe.invoke(null,update,tmp,1280,720,true,all,new ArrayList<String>())==null);
                    copy.seek(pos);copy.write(v);bad++;
                }
            } finally { tmp.delete(); }
            System.out.printf("PASS %s combinations=%d full_hash=%d ranges=%d rejected_byte_changes=%d crossed_boot=reject unknown_self=reject%n",
                update?"Gr 1.17.0":"Gr 1.0.0",count,full,expected.size(),bad);
        }
    }
}
