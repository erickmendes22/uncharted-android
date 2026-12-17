package dev.unchartedg2.game;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.os.Process;
import android.system.Os;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.io.FileWriter;
import java.io.IOException;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import org.libsdl.app.SDLActivity;

/** SDLActivity running uncharted_pc's loader (libmain.so). Arguments: files/args.txt, one per line
 *  (adb shell: /sdcard/Android/data/dev.unchartedg2.game/files/args.txt); without them the launcher.
 *  sceSystemServiceLoadExec (the collection menu starting U2 or U3, a game going back to the menu)
 *  restarts the app: the port writes files/loadexec.txt (the guest path, then its arguments) and the
 *  next start boots that executable with files/args-u1.txt, args-u2.txt or args-u3.txt (if absent:
 *  args.txt for U1; for U2/U3 args.txt with files/u2 or files/u3 and no patches) and the guest
 *  arguments (--guest-argv). Environment: files/env.txt, then env-u1.txt, env-u2.txt or env-u3.txt
 *  for the game started (KEY=VALUE per line; -KEY removes KEY). */
public class GameActivity extends SDLActivity {
    @Override protected void attachBaseContext(android.content.Context base) {super.attachBaseContext(AppLanguage.attach(base));}
    private boolean gameReady;
    private boolean erAot;
    private final EldenCpuMonitor monitor=new EldenCpuMonitor();
    private boolean nativeLibrariesLoaded;
    private void gameState(boolean loading,int mode) {
        if(android.os.Build.VERSION.SDK_INT>=33)try{
            android.app.GameManager manager=getSystemService(android.app.GameManager.class);
            if(manager!=null)manager.setGameState(new android.app.GameState(loading,mode));
        }catch(RuntimeException ignored){}
    }
    public void gameStarted(){runOnUiThread(()->{gameReady=true;gameState(false,android.app.GameState.MODE_GAMEPLAY_INTERRUPTIBLE);});}
    @Override protected void onPause(){monitor.stop();gameState(false,android.app.GameState.MODE_NONE);super.onPause();}
    private final List<String> bootArgs = new ArrayList<>();

    public void exportLogToFolder() { runOnUiThread(()->LogExport.pick(this)); }
    public void quitGame() { runOnUiThread(()->{ finishAndRemoveTask(); new android.os.Handler(android.os.Looper.getMainLooper()).postDelayed(()->android.os.Process.killProcess(android.os.Process.myPid()),200); }); }
    @Override protected void onActivityResult(int request,int result,Intent data) {
        if (!LogExport.result(this,request,result,data)) super.onActivityResult(request,result,data);
    }

    @Override protected void onResume() {
        super.onResume();
        if("com.daedalus.eldenring".equals(getPackageName()))
            monitor.start(this,erAot?"Game ARM64":"Game FEX",null);
        gameState(!gameReady,android.app.GameState.MODE_GAMEPLAY_INTERRUPTIBLE);
        setRequestedOrientation(android.content.pm.ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE);
        getWindow().getDecorView().setSystemUiVisibility(
            android.view.View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY |
            android.view.View.SYSTEM_UI_FLAG_FULLSCREEN |
            android.view.View.SYSTEM_UI_FLAG_HIDE_NAVIGATION |
            android.view.View.SYSTEM_UI_FLAG_LAYOUT_STABLE |
            android.view.View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN |
            android.view.View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
    }

    private File dir() {
        File d = getExternalFilesDir(null);
        return d != null ? d : getFilesDir();
    }

    /** The trimmed non-empty lines of a file (# comments left out if asked); none if it is missing. */
    private static List<String> lines(File f, boolean comments) {
        List<String> out = new ArrayList<>();
        try (BufferedReader r = new BufferedReader(new FileReader(f))) {
            for (String line; (line = r.readLine()) != null;) {
                line = line.trim();
                if (!line.isEmpty() && !(comments && line.startsWith("#"))) out.add(line);
            }
        } catch (IOException e) {
            // missing
        }
        return out;
    }

    /** The game of a boot image, identified by its preparation folder. */
    private static String gameOf(String bootImage) {
        File parent = new File(bootImage).getParentFile();
        String name = parent != null ? parent.getName() : "";
        switch (name) {
        case "u2":
        case "u3":
        case "spiderman":
        case "elden-ring":
            return name;
        default:
            return "u1";
        }
    }

    /** U2's or U3's arguments made from U1's: the boot image and content profile from files/u2 or
     *  files/u3, no patches (they are made for one executable). */
    private static List<String> derived(List<String> u1, String d, String game) {
        List<String> out = new ArrayList<>();
        for (int i = 0; i < u1.size(); i++) {
            String a = u1.get(i);
            if (i == 0) {
                out.add(d + "/" + game + "/boot-linked.bin");
            } else if (a.equals("--content-profile") && i + 1 < u1.size()) {
                out.add(a);
                out.add(d + "/" + game + "/content.bin");
                i++;
            } else if ((a.equals("--patches") || a.equals("--patch-labels")) && i + 1 < u1.size()) {
                i++;
            } else {
                out.add(a);
            }
        }
        return out;
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        if (savedInstanceState == null) LogExport.start(this);
        try {
            createGame(savedInstanceState);
            if (nativeLibrariesLoaded && mBrokenLibraries) {
                LogExport.startupFailure(this, "Checking SDL version",
                    new IllegalStateException("SDL native version " + nativeGetVersion()
                        + " does not match the Java bindings."));
            }
        } catch (LinkageError | RuntimeException failure) {
            LogExport.startupFailure(this, "Starting the game activity", failure);
            throw failure;
        }
    }

    private void createGame(Bundle savedInstanceState) {
        String d = dir().getAbsolutePath();
        new File(d, "user").mkdirs();
        new File(d, "home/.local/share").mkdirs();
        // A pending sceSystemServiceLoadExec: the executable to boot and its guest arguments.
        File loadexec = new File(d, "loadexec.txt");
        List<String> guest = lines(loadexec, false);
        List<String> selectedArgs = lines(new File(d, "args.txt"), true);
        String game = null;
        if (!guest.isEmpty()) {
            loadexec.renameTo(new File(d, "loadexec-last.txt"));
            String exe = new File(guest.get(0)).getName().toLowerCase(Locale.ROOT);
            String selected = selectedArgs.isEmpty() ? "u1" : gameOf(selectedArgs.get(0));
            if (selected.equals("spiderman") || selected.equals("elden-ring")) {
                game = selected;
            } else {
                game = exe.startsWith("big2") ? "u2" : exe.startsWith("big3") ? "u3" : "u1";
            }
            // The menu starts U2 and U3 with "eboot.bin ispartofuccollection"; in that mode U2
            // stays on a gray loading screen (2026-10-21, not understood yet). They start as on
            // their own instead: the path only (loadexec-last.txt keeps the whole request).
            if (game.equals("u2") || game.equals("u3")) guest = guest.subList(0, 1);
            bootArgs.addAll(lines(new File(d, "args-" + game + ".txt"), true));
            if (bootArgs.isEmpty() && !game.equals("u1") && new File(d, game + "/boot-linked.bin").isFile())
                bootArgs.addAll(derived(selectedArgs, d, game));
            try (FileWriter w = new FileWriter(new File(d, "guest-argv.txt"))) {
                for (String a : guest) w.write(a + "\n");
            } catch (IOException e) {
                throw new RuntimeException(e);
            }
        }
        if (bootArgs.isEmpty()) bootArgs.addAll(selectedArgs);
        if (bootArgs.isEmpty()) {
            // Never configured: the launcher finds the game, prepares its files and writes the
            // arguments. SDL starts the game only once the activity resumes, which it will not.
            super.onCreate(savedInstanceState);
            startActivity(new Intent(this, Launcher.class));
            finish();
            return;
        }
        if (!guest.isEmpty()) {
            bootArgs.add("--guest-argv");
            bootArgs.add(d + "/guest-argv.txt");
        }
        if (game == null) game = gameOf(bootArgs.get(0));
        try {
            // The renderer keeps its pipeline cache and settings under $HOME (shadPS4 path_util).
            Os.setenv("HOME", d + "/home", true);
            Os.setenv("XDG_DATA_HOME", d + "/home/.local/share", true);
            Os.setenv("BB_CONFIG", d + "/bbport.ini", true);
            Os.setenv("BB_UI_LANGUAGE",AppLanguage.code(),true);
            // The collection's shaders the upscaler hooks (docs/upscaler.md; run.py sets the same
            // on a PC): the camera velocity pass, the first compute after the lit scene, the
            // first draw into the display buffer. Without them the port never finds the scene and
            // FSR 3.1 / TAA stay off whatever the panel says. env.txt may override them.
            if (!game.equals("spiderman") && !game.equals("elden-ring")) {
                Os.setenv("BB_VELOCITY_PS", "f4b18264", false);
                Os.setenv("BB_UPSCALE_BEFORE_CS", "aec539f0", false);
                Os.setenv("BB_HUDLESS_PS", "484cdbf5", false);
            }
            // Extracted native libraries: hook libraries and custom Vulkan drivers for
            // libadrenotools (BB_VK_DRIVER=libvulkan_freedreno.so selects Turnip).
            Os.setenv("BB_NATIVE_LIB_DIR", getApplicationInfo().nativeLibraryDir, true);
            // sceSystemServiceLoadExec writes its request here (runtime_services.c).
            Os.setenv("BB_LOADEXEC_FILE", d + "/loadexec.txt", true);
            // A memory peek for a hung game (src/probe.c: lines "<address> <length>" moved into
            // the file; the bytes come back in peek.txt.out). A thread polls for the file.
            Os.setenv("BB_PEEK_FILE", d + "/peek.txt", false);
            // files/env.txt: extra environment (KEY=VALUE per line), e.g. BB_DUMP_SHADERS=1; then
            // the started game's env-u1.txt, env-u2.txt or env-u3.txt (-KEY removes KEY).
            for (String name : new String[] {"env.txt", "env-" + game + ".txt"}) {
                for (String line : lines(new File(d, name), true)) {
                    int eq = line.indexOf('=');
                    if (line.startsWith("-")) Os.unsetenv(line.substring(1));
                    else if (eq > 0) Os.setenv(line.substring(0, eq), line.substring(eq + 1), true);
                }
            }
            // The selected locale must reach Orbis, not just Android/ImGui. Set after
            // old per-game environment files so their stale defaults cannot force English.
            Os.setenv("BB_LANGUAGE",Integer.toString(GameLanguage.id(AppLanguage.code(),android.content.res.Resources.getSystem().getConfiguration().getLocales().get(0))),true);
            if (game.equals("elden-ring")) {
                // Keep the original 0.2.16 sampling policy after reading env.txt.
                Os.setenv("BB_ELDEN_AB216","1",true);
                int savedProfile = getSharedPreferences("launcher", MODE_PRIVATE).getInt("er_profile221", 0);
                int profile = savedProfile == 1 || savedProfile == 2 ? savedProfile : 0;
                boolean reads223 = getSharedPreferences("launcher", MODE_PRIVATE).getBoolean("er_reads223", true);
                boolean pending223 = getSharedPreferences("launcher", MODE_PRIVATE).getBoolean("er_pending223", true);
                Os.setenv("BB_ELDEN_NATIVE_READ223", reads223 ? "1" : "0", true);
                Os.setenv("BB_ELDEN_PENDING223", pending223 ? "1" : "0", true);
                LogExport.note(this, "ER223 base=274 nativeReads=" + reads223 + " pending=" + pending223 + "\n");
                Os.setenv("BB_ELDEN_PROFILE221", Integer.toString(profile), true);
                Os.setenv("BB_ELDEN_VRS","0",true);
                Os.setenv("BB_ELDEN_VRS_CUTOUT","0",true);
                String dir=getIntent().getStringExtra("er_aot_dir");
                if (dir!=null) {
                    File work=new File(dir).getCanonicalFile();
                    if(!work.getPath().startsWith(new File(d,"er-aot-v1").getCanonicalPath()+"/") ||
                       !new File(work,"ready").isFile())throw new IllegalStateException("Cache ARM64 inválido");
                    Os.setenv("BB_AOT",new File(work,"libeldenaot.so").getPath(),true);
                    Os.setenv("BB_AOT_MISS_LOG",new File(work,"misses.txt").getPath(),true);
                    bootArgs.set(0,new File(work,"boot-linked.bin").getPath());
                    for(String flag:new String[]{"--patches","--patch-labels"}){
                        int ix=bootArgs.indexOf(flag);
                        if(ix>=0){bootArgs.remove(ix);bootArgs.remove(ix);}
                    }
                    erAot=true;
                }
                int p = bootArgs.indexOf("--patches"), label = bootArgs.indexOf("--patch-labels");
                String profileName = profile == 1 ? "enabled" : profile == 2 ? "automatic" : "0.2.16";
                LogExport.note(this, "ER221 profile=" + profileName + " entry=" +
                    (erAot ? "libmain_aot.so" : "libmain.so") +
                    " renderer=libbbgpu.so experimental=" + (profile == 0 ? 0 : 1) + " mode=" + profile + "\n");
                LogExport.note(this, EldenCpuMonitor.launcherSummary());
                LogExport.note(this, "Launcher patch arguments: " +
                    (p >= 0 && p+1 < bootArgs.size()
                        ? new File(bootArgs.get(p+1)).getName() + " (" + new File(bootArgs.get(p+1)).length() + " bytes)"
                        : "none") + "; labels: " +
                    (label >= 0 && label+1 < bootArgs.size() ? bootArgs.get(label+1) : "none") + "\n");
                File captures = new File(d, "captures");
                captures.mkdirs();
                Os.setenv("BB_CAPTURE_DIR", captures.getAbsolutePath(), true);
                Os.setenv("BB_CAPTURE_BY_FLIP", "1", true);
            }
        } catch (Exception e) {
            throw new RuntimeException(e);
        }
        super.onCreate(savedInstanceState);
    }

    @Override
    protected String[] getLibraries() {
        // libbbgpu.so is not loaded on its own: its runtime_* imports live in libmain.so, which
        // loads it as a dependency (the bionic linker looks them up in that load group's root).
        return new String[] {"c++_shared", "SDL3", "avutil", "swresample", "swscale", "avcodec", "avformat",
                             erAot ? "main_aot" : "main"};
    }

    @Override
    public void loadLibraries() {
        try {
            super.loadLibraries();
            nativeLibrariesLoaded = true;
        } catch (UnsatisfiedLinkError | RuntimeException failure) {
            LogExport.startupFailure(this, "Loading SDL native libraries", failure);
            throw failure;
        }
    }

    @Override
    protected String[] getArguments() {
        return bootArgs.toArray(new String[0]);
    }

    /** Called by the port (runtime_restart, through JNI on one of its threads) just before it ends
     *  this process: the game starts again in a new one (Restart). */
    public void restartApp() {
        Intent i = new Intent(this, Restart.class);
        i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        i.putExtra("pid", Process.myPid());
        startActivity(i);
    }

    /** Starts GameActivity again once the old game process has ended (its GPU device and memory
     *  released); runs in a process of its own (android:process=":restart"). */
    public static class Restart extends Activity {
        @Override
        protected void onCreate(Bundle savedInstanceState) {
            super.onCreate(savedInstanceState);
            int pid = getIntent().getIntExtra("pid", 0);
            if (pid > 0) {
                Process.killProcess(pid);
                for (int i = 0; i < 200 && new File("/proc/" + pid).exists(); i++) {
                    try {
                        Thread.sleep(25);
                    } catch (InterruptedException e) {
                        break;
                    }
                }
            }
            Intent i = new Intent(this, GameActivity.class);
            i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK);
            startActivity(i);
            finish();
            Runtime.getRuntime().exit(0);
        }
    }
}
