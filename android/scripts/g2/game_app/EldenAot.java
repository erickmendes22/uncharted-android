// SPDX-License-Identifier: GPL-2.0-or-later
// ABI and compiler flags from Driveclub 1d1ab4c541e59cfedd56e2ebd6ac465c98c41329.
package dev.unchartedg2.game;
import android.content.Context;
import java.io.*;
import java.nio.file.*;
import java.security.*;
import java.util.*;
import java.util.function.Consumer;
import java.util.regex.*;
import org.json.*;
final class EldenAot {
    private static final String LIBRARY = "libeldenaot.so";
    private static final String COMPILER_VERSION = "3-tlou-string";
    // The ARM64 optimization level is part of the prepared library's identity.
    private static final int AOT_CACHE_REVISION = 46;
    private static final String[] BUNDLE = {
        "helpers-aarch64.o", "libbbcpu-stub.so", "libm.so", "libclang_rt.builtins-aarch64-android.a"
    };
    // The GoW III local profile uses two workers to bound RAM and resumes finished shards.
    private static final List<String> FLAGS = Arrays.asList(
            "--target", "aarch64", "--host", "armv8.2", "--resume-entries",
            "--no-callee-saved", "-O2", "--no-nice", "--progress", "--resume",
            "--jobs", "2", "--shards", "64");
    private static final Pattern TRAPS = Pattern.compile("units with bbr_trap \\(unsupported ops\\):\\s*(\\d+)");
    static String hash(Path p)throws IOException {return hash(p,null);}
    static String hash(Path p, Job job)throws IOException {
        try(InputStream in=Files.newInputStream(p)){
            MessageDigest d=MessageDigest.getInstance("SHA-256");
            byte[] buf=new byte[262144];
            for(int n;(n=in.read(buf))>0;){if(job!=null)job.check();d.update(buf,0,n);}
            StringBuilder s=new StringBuilder();
            for(byte b:d.digest())s.append(String.format(Locale.ROOT,"%02x",b&255));
            return s.toString();
        }catch(NoSuchAlgorithmException e){throw new IOException(e);}
    }
    static String readText(Path path)throws IOException {
        return new String(Files.readAllBytes(path),java.nio.charset.StandardCharsets.UTF_8);
    }
    private static long verifiedUnits(Path work) throws IOException {
        Path library = work.resolve(LIBRARY);
        byte[] elf = new byte[20];
        try (DataInputStream raw = new DataInputStream(Files.newInputStream(library))) { raw.readFully(elf); }
        if (elf[0] != 0x7f || elf[1] != 'E' || elf[2] != 'L'
                || elf[3] != 'F' || elf[4] != 2 || elf[5] != 1 || elf[16] != 3
                || elf[17] != 0 || (elf[18] & 0xff) != 183 || elf[19] != 0) {
            throw new IOException("Resultado AOT não é uma biblioteca ARM64");
        }
        try {
            JSONObject meta = new JSONObject(readText(work.resolve("libeldenaot.json")));
            long units = meta.optLong("unit_count");
            String stats = readText(work.resolve("compile.txt"));
            Matcher traps = TRAPS.matcher(stats);
            if (meta.optInt("abi_version") != 2 || units <= 0 || meta.optLong("so_size") != Files.size(library) ||
                    !COMPILER_VERSION.equals(meta.optString("compiler_version")) ||
                    !meta.optString("so_sha256").equals(hash(library)) || !traps.find() ||
                    stats.contains("LoadMemTSO") || stats.contains("StoreMemTSO")) {
                throw new IOException("O cache AOT falhou na validação do ABI, SHA-256 ou relatório");
            }
            if (!traps.group(1).equals("0")) {
                throw new IOException("AOT deixou " + traps.group(1) + " unidades sem tradução ARM64");
            }
            AotEntryCoverage.requireUnits(work.resolve("required-entries.txt"), work.resolve("unit-map.txt"), units);
            return units;
        } catch (JSONException invalid) {
            throw new IOException("Metadados AOT inválidos", invalid);
        }
    }
    static final class Job {
        volatile boolean cancelled;
        private volatile Process child;
        void cancel() {
            cancelled=true;
            Process p=child;
            if(p!=null) p.destroyForcibly();
        }
        void attach(Process p) {
            child=p;
            if(cancelled) p.destroyForcibly();
        }
        void check() throws InterruptedIOException {
            if(cancelled) throw new InterruptedIOException("AOT interrompido");
        }
        void finish(Process p) {
            if(p.isAlive()) p.destroyForcibly();
            boolean interrupted=false;
            for(;;) {
                try { p.waitFor(); break; }
                catch(InterruptedException e) { interrupted=true; }
            }
            child=null;
            if(interrupted) Thread.currentThread().interrupt();
        }
    }
    static synchronized File prepare(Context ctx,File game,File boot,File patches,Consumer<String> progress, Job job)throws Exception {
        job.check();
        Path compiler=Paths.get(ctx.getApplicationInfo().nativeLibraryDir,"libbbrecomp.so");
        String digest=hash(compiler,job);
        if(!digest.equals("a42fcf9c813a3da652b607c9b49a425e227ac40171842018b19d663c7406c78d"))
            throw new IOException("Compilador ARM64 incompatível");
        String bootHash=hash(boot.toPath(),job), patchHash=patches==null?"none":hash(patches.toPath(),job);
        job.check();
        Path work=Files.createDirectories(ctx.getFilesDir().toPath().resolve("er-aot-v1").resolve(bootHash).resolve(patchHash));
        Path input=work.resolve("boot-linked.bin"), ready=work.resolve("ready"), lib=work.resolve(LIBRARY);
        List<Long> extra=AotEntryCoverage.misses(work.resolve("misses.txt"));
        if(Files.isRegularFile(ready)){
            try {
                if(readText(ready).equals(digest+hash(input,job)+hash(lib,job)) &&
                    AotEntryCoverage.read(work.resolve("required-entries.txt")).containsAll(extra)){
                    verifiedUnits(work);
                    return work.toFile();
                }
            }catch(InterruptedIOException cancelled){throw cancelled;}catch(IOException stale){progress.accept("Reconstruindo o cache AOT");}
            Files.delete(ready);
        }
        job.check();
        Path bundle=Files.createDirectories(work.resolve("bundle"));
        for(String file:BUNDLE)try(InputStream in=ctx.getAssets().open("aot/bundle/"+file)){
            Files.copy(in,bundle.resolve(file),StandardCopyOption.REPLACE_EXISTING);
        }
        job.check();
        List<Long> starts=AotBootImage.write(boot.toPath(),patches==null?null:patches.toPath(),input,work.resolve("link.json"));
        if(!hash(boot.toPath(),job).equals(bootHash) || (patches!=null && !hash(patches.toPath(),job).equals(patchHash)))
            throw new IOException("Arquivos alterados durante a preparação");
        Path entries=work.resolve("required-entries.txt");
        Path empty=work.resolve("empty.txt");Files.write(empty,new byte[0]);
        if (!extra.isEmpty()) {
            progress.accept("Recompilando com "+extra.size()+" entradas do log AOT");
            starts.addAll(extra);
        }
        List<String> pcs=AotEntryCoverage.write(entries,starts,empty);
        Files.deleteIfExists(lib);Files.deleteIfExists(work.resolve("libeldenaot.json"));
        Path stats=work.resolve("compile.txt"),map=work.resolve("unit-map.txt");
        Files.deleteIfExists(stats);Files.deleteIfExists(map);
        List<String> cmd=new ArrayList<>(Arrays.asList(compiler.toString(),"--boot",input.toString(),
            "--game-dir",game.getAbsolutePath(),"--prx-dir",game.getAbsolutePath(),
            "--so",lib.toString(),"--stats",stats.toString(),"--bundle-dir",bundle.toString(),
            "--dump-units",map.toString(),"--extra-entries",entries.toString(),"--check-entries",String.join(",",pcs)));
        cmd.addAll(FLAGS);
        job.check();
        Process p=new ProcessBuilder(cmd).directory(work.toFile()).redirectErrorStream(true).start();
        job.attach(p);
        boolean done=false;
        String error="";
        try(BufferedReader r=new BufferedReader(new InputStreamReader(p.getInputStream()));
            PrintWriter log=new PrintWriter(work.resolve("compiler.log").toFile())){
            for(String line;(line=r.readLine())!=null;){
                log.println(line);
                if(line.startsWith("BBR-PROGRESS "))progress.accept("ARM64 sem TSO · "+line.substring(13));
                if(line.startsWith("BBR-ERROR "))error=line.substring(10);
                if(line.equals("BBR-DONE 0"))done=true;
            }
            int result=p.waitFor();
            if(result!=0 || !done)throw new IOException("Compilação ARM64 ("+result+") "+error);
        }finally{job.finish(p);}
        job.check();
        long n=verifiedUnits(work);
        if(!lib.toFile().setReadOnly())throw new IOException("Não foi possível proteger a biblioteca AOT");
        Files.write(ready,(digest+hash(input,job)+hash(lib,job)).getBytes(java.nio.charset.StandardCharsets.US_ASCII));
        progress.accept("ARM64 pronto · "+n+" unidades");
        return work.toFile();
    }
}