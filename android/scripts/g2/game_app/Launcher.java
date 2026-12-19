package dev.unchartedg2.game;

import static dev.unchartedg2.game.PatchRecipe.hex;
import static dev.unchartedg2.game.PatchRecipe.unhex;

import android.app.Activity;
import android.app.ActivityManager;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.res.ColorStateList;
import android.content.res.Configuration;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.net.Uri;
import android.os.Bundle;
import android.os.Environment;
import android.provider.DocumentsContract;
import android.provider.Settings;
import android.system.Os;
import android.system.OsConstants;
import android.text.InputType;
import android.util.TypedValue;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.TextView;
import java.io.File;
import java.io.FileOutputStream;
import java.io.FileWriter;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import org.json.JSONArray;
import org.json.JSONObject;

/** The app's first screen: the folder with the user's own decrypted game (a PS4 dump of
 *  Uncharted: The Nathan Drake Collection), the loader's files made from it on the device
 *  (libbbprepare.so: the port's scripts/prepare.py and link_modules.py in C), a few settings,
 *  then GameActivity with files/args*.txt and env*.txt written from them. Nothing of the game
 *  ships with the app: the patch presets are checked against the user's executables first.
 *  adb automation: am start -n <app>/dev.unchartedg2.game.Launcher --es game_dir <path> [--ez backup_saves true]
 *  [--es driver turnip|system|pkg:<name>] [--es driver_zip <path>: install and select that package]
 *  [--es extra_env "KEY=VALUE\\nKEY=VALUE": the extra environment field]
 *  [--ez prepare true] [--ez play true]. */
public class Launcher extends Activity {
    static {
        System.loadLibrary("bbprepare");
    }

    /** null on success, else the reason (game_prepare.c). */
    static native String prepareGame(String gameDir, String exe, String outDir, boolean includeWebApi);

    /** A value of sce_sys/param.sfo as text, null if missing. */
    static native String sfoValue(String gameDir, String key);
    static native long gpuChipId();

    /** The three games: id, executable, folder under files/ ("" = files/ itself), the
     *  resolution recipe asset (scripts/g2/recipe_from_preset.py). */
    private static final String[][] GAMES = {
        {"u1", "eboot.bin", "", "recipes/u1.json"},
        {"u2", "big2-ps4_Shipping.elf", "u2", "recipes/u2.json"},
        {"u3", "big3-ps4_Shipping.elf", "u3", "recipes/u3.json"},
    };
    private static final String[][] ELDEN_RING = {{"elden-ring", "eboot.bin", "elden-ring", null}};
    private static final String[][] SPIDER_MAN = {{"spiderman", "eboot.bin", "spiderman", null}};
    private static final String SPIDER_MAN_PATCHES = "spider-man-patches.json";
    private boolean spiderManApp() { return "com.daedalus.spiderman".equals(getPackageName()); }
    private boolean eldenRingApp() { return "com.daedalus.eldenring".equals(getPackageName()); }
    private boolean standaloneApp() { return spiderManApp() || eldenRingApp(); }

    private String appTitle() {
        if (eldenRingApp()) return "Elden Ring Daedalus";
        return spiderManApp() ? "Spider-Man Daedalus" : "Uncharted Daedalus";
    }
    /** The sizes the game can render at: its own 1920x1080 and three below it, made by the
     *  recipes' byte patches (the display configuration's size pairs and the light tile grid). */
    private static final String[][] RESOLUTIONS = {
        {"640x360", "640x360 (fastest, a soft picture)"},
        {"832x468", "832x468 (Bachata patch)"},
        {"960x540", "960x540"},
        {"1280x720", "1280x720 (recommended)"},
        {"1920x1080", "1920x1080, the game's own (much slower)"},
    };
    private static final String[] MODULES = {"sce_module/libc.prx", "sce_module/libSceFios2.prx", "sce_sys/param.sfo"};
    private static final String ELDEN_RING_WEB_API = "sce_module/libSceNpCppWebApi.prx";
    private static final int PICK_FOLDER = 1, PICK_DRIVER = 2, PICK_LOSSLESS = 3;
    /** Where driver packages are downloaded from: the GitHub releases of the community Turnip
     *  builds (the zips the Android emulators share: meta.json and the driver library). */
    private static final String[] DRIVER_SOURCES = {
        "K11MCH1/AdrenoToolsDrivers", "MrPurple666/purple-turnip", "StevenMXZ/Adreno-Tools-Drivers",
    };

    private SharedPreferences prefs;
    private File files;
    private TextView folderText, folderInfo, statusText;
    private TextView homeFolderInfo;
    private android.widget.ImageView eldenCover;
    private String coverPath;
    private android.graphics.Bitmap landscapeArt;
    private EditText pathEdit, extraEnv;
    private Button accessButton, playButton;
    private Button homeAccessButton;
    private RadioGroup gameSelect;
    private RadioGroup resolution;
    private RadioGroup fpsLimit;
    private RadioGroup touchPad;
    private CheckBox showFps, uncapped;
    private LinearLayout driverList;
    private RadioGroup drivers;
    private volatile boolean busy;
    private long gpuChip;
    private PkgInstaller pkgInstaller;
    private int pendingPkg=-1;
    private int selectedPage;
    private ScrollView pageScroll;
    private android.app.AlertDialog activeDialog;

    @Override protected void attachBaseContext(android.content.Context base) {super.attachBaseContext(AppLanguage.attach(base));}

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        gpuChip = gpuChipId();
        // The home screen icon while a game runs: back to it, not a new menu. GameActivity is a
        // task of its own (singleInstance; after a restart into U2/U3 too) and this activity
        // finishes when it starts the game, so the icon found no task of the launcher to resume.
        Intent start = getIntent();
        if (Intent.ACTION_MAIN.equals(start.getAction()) && start.hasCategory(Intent.CATEGORY_LAUNCHER)
                && resumeGame()) {
            finish();
            return;
        }
        prefs = getSharedPreferences("launcher", MODE_PRIVATE);
        if (eldenRingApp() && !prefs.getBoolean("er_defaults234",false)) {
            // Legacy 0 meant original grass. Never reinterpret it as a request for no grass.
            prefs.edit().putBoolean("er_defaults234",true).putString("driver","er16")
                .putInt("er_grass234",4096).remove("er_grass217")
                .remove("er_profile220").remove("er_profile221").remove("er16_g8")
                .remove("er_geometry211").remove(PatchRecipe.EldenEffect.MESH_LOD.preference)
                .remove(PatchRecipe.EldenEffect.ONE_SHADOW_CASCADE.preference)
                .remove(PatchRecipe.EldenEffect.DYNAMIC_SHADOWS.preference)
                .remove("elden_vrs").remove("elden_vrs_cutout").apply();
        }
        if (eldenRingApp() && prefs.contains("er_cpu7_g8"))
            prefs.edit().remove("er_cpu7_g8").apply();
        // Scripted tests (adb shell am start ... --es resolution 960x540 --es fps_limit 30): the
        // same settings a finger sets, stored before the views read them.
        if (getIntent().hasExtra("resolution")) prefs.edit().putString("resolution", getIntent().getStringExtra("resolution")).apply();
        if (getIntent().hasExtra("fps_limit")) prefs.edit().putString("fps_limit", getIntent().getStringExtra("fps_limit")).apply();
        if (getIntent().hasExtra("touch_pad")) prefs.edit().putString("touch_pad", getIntent().getStringExtra("touch_pad")).apply();
        if (!eldenRingApp() && getIntent().hasExtra("driver")) prefs.edit().putString("driver", getIntent().getStringExtra("driver")).apply();
        if (!eldenRingApp() && getIntent().hasExtra("extra_env")) // "\\n" between the lines (adb passes one string)
            prefs.edit().putString("extra_env", getIntent().getStringExtra("extra_env").replace("\\n", "\n")).apply();
        if (!eldenRingApp() && getIntent().hasExtra("driver_zip")) {
            try (InputStream in = new java.io.FileInputStream(getIntent().getStringExtra("driver_zip"))) {
                prefs.edit().putString("driver", "pkg:" + installDriver(in, "driver")).apply();
            } catch (IOException e) {
                android.util.Log.w("Launcher", "driver_zip: " + e.getMessage());
            }
        }
        File d = getExternalFilesDir(null);
        files = d != null ? d : getFilesDir();
        pkgInstaller = new PkgInstaller(this,(active,message)->{busy=active;status(message);refresh();});
        if(!prefs.getBoolean("ui_v027",false)) {
            prefs.edit().putBoolean("ui_v027",true).putInt("mobile_upscale",0).apply();
            iniPut("touch_mobile","0");iniPut("hud_scale","1.25");iniPut("upscaler","off");
        }
        if(!prefs.getBoolean("ui_v028",false)) {
            prefs.edit().putBoolean("ui_v028",true).apply();
            iniPut("hud_position","0");iniPut("hud_scale","1.0");
        }
        if(prefs.getInt("mobile_upscale",0)==5)prefs.edit().putInt("mobile_upscale",4).apply();
        if("fsr3".equals(iniGet("frame_gen")) || "dlss".equals(iniGet("frame_gen")))iniPut("frame_gen","off");
        if(savedInstanceState!=null)selectedPage=savedInstanceState.getInt("selected_page",0);
        // Request before any game/storage action, once. A refusal keeps a manual retry button.
        if(!Environment.isExternalStorageManager() && !prefs.getBoolean("storage_requested",false)) {
            requestStorageAccess();
        }
        buildViews();
        if(Environment.isExternalStorageManager())handle(getIntent());else refresh();
        if(savedInstanceState!=null){final int y=savedInstanceState.getInt("page_scroll",0);pageScroll.post(()->pageScroll.scrollTo(0,y));}
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        if(Environment.isExternalStorageManager())handle(intent);
    }

    private void requestStorageAccess() {
        try {
            startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                    Uri.parse("package:"+getPackageName())));
            prefs.edit().putBoolean("storage_requested",true).apply();
        } catch(android.content.ActivityNotFoundException noAppPage) {
            try {startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
                prefs.edit().putBoolean("storage_requested",true).apply();
            }catch(android.content.ActivityNotFoundException unavailable){android.util.Log.w("Launcher","Storage permission settings unavailable");}
        }
    }

    @Override protected void onSaveInstanceState(Bundle state) {
        state.putInt("selected_page",selectedPage);
        if(pageScroll!=null)state.putInt("page_scroll",pageScroll.getScrollY());
        if(extraEnv!=null)prefs.edit().putString("extra_env",extraEnv.getText().toString()).apply();
        super.onSaveInstanceState(state);
    }

    @Override public void onConfigurationChanged(android.content.res.Configuration config) {
        super.onConfigurationChanged(config);
        // Rebuild responsive rows from current bounds, keeping the same activity and its
        // installer/preparation workers alive. Old dialogs retain the previous orientation.
        if(activeDialog!=null){activeDialog.dismiss();activeDialog=null;}
        final int y=pageScroll!=null?pageScroll.getScrollY():0;
        final String path=pathEdit!=null?pathEdit.getText().toString():"";
        if(extraEnv!=null)prefs.edit().putString("extra_env",extraEnv.getText().toString()).apply();
        buildViews();refresh();pathEdit.setText(path);
        pageScroll.post(()->{pageScroll.scrollTo(0,y);pageScroll.requestApplyInsets();});
    }

    /** Brings the running game's task to the front; false when no game runs. */
    private boolean resumeGame() {
        ActivityManager am = getSystemService(ActivityManager.class);
        if (am == null) return false;
        for (ActivityManager.AppTask task : am.getAppTasks()) {
            try {
                ActivityManager.RecentTaskInfo info = task.getTaskInfo();
                if (eldenRingApp() && info.id == getTaskId()) continue;
                if (info.isRunning && info.baseActivity != null
                        && GameActivity.class.getName().equals(info.baseActivity.getClassName())) {
                    task.moveToFront();
                    return true;
                }
            } catch (IllegalArgumentException gone) {
                // the task ended meanwhile
            }
        }
        return false;
    }

    /** The adb automation extras: game_dir, backup_saves, prepare, play. */
    private void handle(Intent intent) {
        String dir = intent.getStringExtra("game_dir");
        if (dir != null) setFolder(dir);
        refresh();
        if (busy) return;
        if (intent.getBooleanExtra("backup_saves", false)) {
            if(busy)return;
            String done = backupSaves();
            status(done != null ? "Saves copied to " + done : "Backing up failed.");
        }
        if (intent.getBooleanExtra("prepare", false)) prepare(intent.getBooleanExtra("play", false));
        else if (intent.getBooleanExtra("play", false)) play();
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (eldenRingApp()) monitor.start(this,"Launcher",null);
        refresh(); // back from permissions
        if(pendingPkg>=0 && Environment.isExternalStorageManager()){int mode=pendingPkg;pendingPkg=-1;pkgInstaller.pick(mode);}
    }

    // ---- views ----
    // Plain widgets styled by hand (no AndroidX in this build): the theme's accent colour, sections
    // as rounded cards, a filled Play button, outlined secondary buttons, muted explanations.

    private int accent, muted, cardColor;

    private void initPalette() {
        boolean spiderMan = spiderManApp();
        accent = spiderMan ? 0xFFF88987 : 0xFFCBA66B;
        muted = spiderMan ? 0xFFD4B6B7 : 0xFFB9AC94;
        cardColor = spiderMan ? 0xEF251B22 : 0xEF191D1A;
        int systemBar = spiderMan ? 0xFF151119 : 0xFF101511;
        if (eldenRingApp()) {
            accent = 0xFFE5C47F;
            muted = 0xFFB3C6BB;
            cardColor = 0xF0142925;
            systemBar = 0xFF091916;
        }
        getWindow().setStatusBarColor(systemBar);
        getWindow().setNavigationBarColor(systemBar);
    }

    private TextView text(LinearLayout parent, String s, float size, boolean bold) {
        TextView t = new TextView(this);
        t.setText(AppLanguage.text(s));
        t.setTextSize(size);
        t.setTextColor(0xFFF4EFDF);
        if (bold) t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setPadding(0, dp(6), 0, dp(2));
        parent.addView(t);
        return t;
    }

    private TextView note(LinearLayout parent, String s) {
        TextView t = text(parent, s, 14, false);
        t.setTextColor(muted);
        t.setLineSpacing(0, 1.1f);
        return t;
    }

    private LinearLayout card(LinearLayout parent, String title) {
        LinearLayout c = new LinearLayout(this);
        c.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(cardColor);
        bg.setStroke(dp(1), eldenRingApp() ? 0x52688B78 : 0x555F553A);
        bg.setCornerRadius(dp(16));
        c.setBackground(bg);
        c.setPadding(dp(18), dp(12), dp(18), dp(16));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,
                                                                     ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.topMargin = dp(12);
        parent.addView(c, lp);
        if (title != null) {
            TextView heading=text(c,title,15,true);heading.setTextColor(accent);
            int kind=title.contains("CONTROL")?5:title.contains("DISPLAY")||title.contains("RESOLUTION")?1:title.contains("GAME")?0:2;
            ExpeditionIcon icon=new ExpeditionIcon(kind,accent);icon.setBounds(0,0,dp(20),dp(20));
            heading.setCompoundDrawables(icon,null,null,null);heading.setCompoundDrawablePadding(dp(10));
            heading.setPadding(0,0,0,dp(8));
        }
        return c;
    }

    private LinearLayout row(LinearLayout parent) {
        LinearLayout r = new LinearLayout(this);
        r.setOrientation(getResources().getConfiguration().screenWidthDp < 600 ? LinearLayout.VERTICAL : LinearLayout.HORIZONTAL);
        parent.addView(r);
        return r;
    }

    private Button button(LinearLayout parent, String s, View.OnClickListener l) {
        Button b = new Button(this, null, android.R.attr.borderlessButtonStyle);
        b.setText(AppLanguage.text(s));
        int iconKind=s.toLowerCase(Locale.ROOT).contains("folder")?4:s.toLowerCase(Locale.ROOT).contains("game")?5:s.toLowerCase(Locale.ROOT).contains("upscale")?1:2;
        ExpeditionIcon icon=new ExpeditionIcon(iconKind,accent);icon.setBounds(0,0,dp(22),dp(22));
        b.setCompoundDrawables(icon,null,null,null);b.setCompoundDrawablePadding(dp(10));
        b.setAllCaps(false);
        b.setOnClickListener(l);
        b.setTextColor(new ColorStateList(new int[][] {{-android.R.attr.state_enabled}, {}},
                                          new int[] {muted, accent}));
        b.setMinHeight(dp(52));
        b.setMinimumHeight(dp(52));
        b.setPadding(dp(18), 0, dp(18), 0);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Color.TRANSPARENT);
        bg.setStroke(dp(1), (accent & 0x00FFFFFF) | 0x66000000);
        bg.setCornerRadius(dp(22));
        b.setBackground(new RippleDrawable(ColorStateList.valueOf((accent & 0x00FFFFFF) | 0x33000000), bg, null));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(parent.getOrientation() == LinearLayout.HORIZONTAL ? 0 : ViewGroup.LayoutParams.MATCH_PARENT,
                                                                     ViewGroup.LayoutParams.WRAP_CONTENT);
        if (parent.getOrientation() == LinearLayout.HORIZONTAL) lp.weight = 1;
        b.setMinWidth(0); b.setMinimumWidth(0);
        lp.topMargin = dp(8);
        lp.rightMargin = dp(8);
        parent.addView(b, lp);
        return b;
    }

    private Button primaryButton(LinearLayout parent, String s, View.OnClickListener l) {
        Button b = new Button(this, null, android.R.attr.borderlessButtonStyle);
        b.setText(AppLanguage.text(s));
        b.setAllCaps(false);
        b.setOnClickListener(l);
        ExpeditionIcon playIcon=new ExpeditionIcon(6,0xFF181910);playIcon.setBounds(0,0,dp(24),dp(24));
        b.setCompoundDrawables(playIcon,null,null,null);b.setCompoundDrawablePadding(dp(12));
        b.setTextSize(18);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setTextColor(0xFF181910);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(new ColorStateList(new int[][] {{-android.R.attr.state_enabled}, {}},
                                       new int[] {(accent & 0x00FFFFFF) | 0x59000000, accent}));
        if (eldenRingApp()) {
            b.setTypeface(Typeface.create("serif",Typeface.BOLD));
            b.setLetterSpacing(.07f);
            b.setTextSize(21);
            bg.setColors(new int[]{0xFFC99B52,0xFFFFE3A1,0xFFD2A95F});
            bg.setOrientation(GradientDrawable.Orientation.LEFT_RIGHT);
            bg.setStroke(dp(1),0xFFF5D89C);
        }
        bg.setCornerRadius(dp(eldenRingApp()?14:28));
        b.setBackground(new RippleDrawable(ColorStateList.valueOf(0x33FFFFFF), bg, null));
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(56));
        lp.topMargin = dp(14);
        parent.addView(b, lp);
        return b;
    }

    private CheckBox check(LinearLayout parent, String s, String key, boolean byDefault) {
        CheckBox c = new CheckBox(this);
        c.setText(AppLanguage.text(s));
        if (eldenRingApp()) {
            c.setMinHeight(dp(48));
            c.setTextSize(15);
            c.setPadding(dp(8),dp(5),0,dp(5));
        }
        c.setChecked(prefs.getBoolean(key, byDefault));
        c.setOnCheckedChangeListener((v, on) -> prefs.edit().putBoolean(key, on).apply());
        parent.addView(c);
        return c;
    }

    private void openLink(String url) {startActivity(new Intent(Intent.ACTION_VIEW,Uri.parse(url)));}

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }

    private void buildViews() {
        initPalette();
        boolean spiderMan = spiderManApp();
        boolean standalone = standaloneApp();
        boolean ring = eldenRingApp();
        boolean wide = ring && getResources().getConfiguration().screenWidthDp >= 640;
        LinearLayout shell = new LinearLayout(this);
        shell.setOrientation(LinearLayout.VERTICAL);
        shell.setBackground(new GradientDrawable(GradientDrawable.Orientation.TL_BR,
            ring ? new int[] {0xFF16342A,0xFF081916,0xFF111D1B} : spiderMan ? new int[] {0xFF351821, 0xFF14131C, 0xFF241A27}
                      : new int[] {0xFF26342A, 0xFF111713, 0xFF1D1913}));
        TextView brand = text(shell, appTitle(), 26, true);
        brand.setTypeface(Typeface.create("serif", Typeface.BOLD));
        brand.setLetterSpacing(0.025f);
        if (ring) brand.setVisibility(View.GONE);
        brand.setPadding(dp(22), dp(14), dp(16), 0);
        if (!standalone) {
            TextView subtitle = note(shell, "THE NATHAN DRAKE COLLECTION");
            subtitle.setTextSize(11);
            subtitle.setPadding(dp(22), 0, dp(16), dp(8));
        }
        ScrollView scroll = new ScrollView(this);
        pageScroll=scroll;
        scroll.setFillViewport(true);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(20), dp(20), dp(20), dp(28));
        if (ring) root.setPadding(dp(16),dp(4),dp(16),dp(20));
        scroll.addView(root);

        LinearLayout[] pages = new LinearLayout[4];
        for (int n = 0; n < pages.length; n++) {
            pages[n] = new LinearLayout(this);
            pages[n].setOrientation(LinearLayout.VERTICAL);
            root.addView(pages[n]);
            pages[n].setVisibility(n == selectedPage ? View.VISIBLE : View.GONE);
        }
        LinearLayout home = pages[0], patches = pages[1], config = pages[2], about = pages[3];
        if (!standalone) addUnchartedArtwork(home);
        LinearLayout launchArea = home;
        if (ring) {
            if (wide) {
                LinearLayout strip = row(home);
                strip.setGravity(android.view.Gravity.CENTER_VERTICAL);
                addEldenArt(strip,true);
                launchArea=new LinearLayout(this);
                launchArea.setOrientation(LinearLayout.VERTICAL);
                strip.addView(launchArea,new LinearLayout.LayoutParams(0,-2,1f));
            } else addEldenArt(home,false);
        }
        LinearLayout games = card(launchArea, ring ? er("YOUR GAME","SEU JOGO")
            : standalone ? "GAME INSTALLATION" : "CHOOSE YOUR ADVENTURE");
        gameSelect = new RadioGroup(this);
        String[] names = {"UNCHARTED  ·  Drake's Fortune", "UNCHARTED 2  ·  Among Thieves", "UNCHARTED 3  ·  Drake's Deception"};
        for (int n = 0; n < GAMES.length; n++) {
            RadioButton game = new RadioButton(this);
            game.setId(View.generateViewId()); game.setTag(GAMES[n][0]);
            game.setText(AppLanguage.text(names[n])); game.setMinHeight(dp(56));
            gameSelect.addView(game);
            if (GAMES[n][0].equals(prefs.getString("selected_game", "u1"))) gameSelect.check(game.getId());
        }
        gameSelect.setOnCheckedChangeListener((group, id) -> {
            RadioButton game = group.findViewById(id);
            if (game != null) prefs.edit().putString("selected_game", (String)game.getTag()).apply();
        });
        if (ring) {
            // Load only the installed game's icon. No guest assets in the APK.
            eldenCover=new android.widget.ImageView(this);
            eldenCover.setScaleType(android.widget.ImageView.ScaleType.CENTER_CROP);
            eldenCover.setVisibility(View.GONE);
            coverPath=null;
            TextView heading=(TextView)games.getChildAt(0);
            games.removeView(heading);
            LinearLayout library=new LinearLayout(this);
            library.setGravity(android.view.Gravity.CENTER_VERTICAL);
            LinearLayout.LayoutParams thumbnail=new LinearLayout.LayoutParams(dp(42),dp(42));
            thumbnail.rightMargin=dp(12);
            library.addView(eldenCover,thumbnail);
            library.addView(heading,new LinearLayout.LayoutParams(0,-2,1));
            games.addView(library);
        }
        games.addView(gameSelect);
        playButton = primaryButton(games, standalone ? "Play" : "CONTINUE ADVENTURE", v -> play());
        button(games,"Choose game folder",v->{startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE),PICK_FOLDER);});
        if (standalone) {
            homeAccessButton = button(games, "Allow access to all files", v -> requestStorageAccess());
            homeFolderInfo = note(games, "");
            if (ring) {
                homeFolderInfo.setMaxLines(3);
                homeFolderInfo.setEllipsize(android.text.TextUtils.TruncateAt.END);
            }
        }
        if (ring) {
            button(games,er("Install game PKG","Instalar jogo por PKG"),v->installPkg(0));
            button(games,er("Install update PKG","Instalar atualização por PKG"),v->installPkg(1));
            button(games,er("Install DLC PKG","Instalar DLC por PKG"),v->installPkg(2));
        } else if (!standalone) {
            button(games,"Install game PKG",v->installPkg(false));
            button(games,"Install update PKG",v->installPkg(true));
        }
        statusText = note(shell, "");
        statusText.setPadding(dp(22), 0, dp(22), dp(4));
        root = home;
        LinearLayout folder = card(config, "GAME INSTALLATION");
        folderText = text(folder, "", 15, false);
        folderInfo = note(folder, "");
        LinearLayout row = row(folder);
        button(row, "Choose folder", v -> {
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
            startActivityForResult(i, PICK_FOLDER);
        });
        accessButton = button(row, "Allow access to all files", v -> requestStorageAccess());
        pathEdit = new EditText(this);
        pathEdit.setHint(AppLanguage.text("Game folder path"));
        pathEdit.setSingleLine(true);
        pathEdit.setTextSize(14);
        pathEdit.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        folder.addView(pathEdit);
        button(folder, "Use this path", v -> {
            String p = pathEdit.getText().toString().trim();
            if (!p.isEmpty()) setFolder(p);
            refresh();
        });


        LinearLayout page = root;
        if (spiderMan) buildSpiderManPatchOptions(patches);
        else if (eldenRingApp()) {
            note(patches,er("Performance profile · 0.2.16 (stable)",
                            "Perfil de desempenho · 0.2.16 (estável)"));
            LinearLayout options=card(patches,er("RESOLUTION & FPS","RESOLUÇÃO E FPS"));
            final String[] sizes=PatchRecipe.ELDEN_RESOLUTIONS.toArray(new String[0]);
            String[] labels=new String[sizes.length];
            for(int n=0;n<sizes.length;n++) labels[n]=sizes[n].replace('x','×');
            Button choose=button(options,er("Resolution","Resolução")+"  ·  "+eldenRingResolution().replace('x','×'),null);
            choose.setOnClickListener(v -> new ExpeditionDialog(this)
                .setTitle(er("Render resolution","Resolução interna"))
                .setSingleChoiceItems(labels,PatchRecipe.ELDEN_RESOLUTIONS.indexOf(eldenRingResolution()),(dialog,n)->{
                    prefs.edit().putString("elden_resolution",sizes[n]).apply();
                    choose.setText(er("Resolution","Resolução")+"  ·  "+labels[n]);
                    dialog.dismiss();
                }).setNegativeButton(AppLanguage.text("Cancel"),null).show());
            check(options,"60 FPS","elden_patch_60fps",true);
            note(options,er("Gr 1.0.0 / 1.17.0 · Applied at next launch.","Gr 1.0.0 / 1.17.0 · Aplicados ao iniciar o jogo."));
            LinearLayout cpu=card(patches,"CPU");
            check(cpu,er("Hybrid AOT · ARM64 (experimental)","AOT híbrido · ARM64 (experimental)"),"er_aot242",false);
            note(cpu,er("Learns blocks on first launch. Precompiles them before play on later launches. FEX handles the rest.",
                        "Aprende blocos na primeira execução. Nas próximas, pré-compila antes de jogar. O FEX executa os demais."));
            LinearLayout effects=card(patches,er("IMAGE EFFECTS","EFEITOS DE IMAGEM"));
            erPatch(effects,PatchRecipe.EldenEffect.DOF,"Desativar profundidade de campo");
            erPatch(effects,PatchRecipe.EldenEffect.BLOOM,"Desativar brilho difuso (bloom)");
            erPatch(effects,PatchRecipe.EldenEffect.SSAO,"Desativar oclusão de ambiente (SSAO)");
            erPatch(effects,PatchRecipe.EldenEffect.DECALS,"Desativar marcas nas superfícies");
            erPatch(effects,PatchRecipe.EldenEffect.ONE_SHADOW_CASCADE,"Reduzir sombras direcionais para uma cascata");
            erPatch(effects,PatchRecipe.EldenEffect.DYNAMIC_SHADOWS,"Desativar sombras dinâmicas de objetos");
            LinearLayout detail=card(patches,er("WORLD DETAIL","DETALHES DO CENÁRIO"));
            final String title=er("Grass instances","Instâncias de grama")+"  ·  ";
            final String[] grassLabels={er("Default","Padrão"),
                er("Reduced · 2,048","Reduzida · 2.048")};
            Button grassButton=button(detail,title+grassLabels[EldenGrass.LEVELS.indexOf(grassLimit())],null);
            grassButton.setOnClickListener(v -> new ExpeditionDialog(this)
                .setTitle(er("Grass instances","Instâncias de grama"))
                .setSingleChoiceItems(grassLabels,EldenGrass.LEVELS.indexOf(grassLimit()),(dialog,n)->{
                    prefs.edit().putInt("er_grass234",EldenGrass.LEVELS.get(n)).apply();
                    grassButton.setText(title+grassLabels[n]);
                    dialog.dismiss();
                }).setNegativeButton(AppLanguage.text("Cancel"),null).show());
            note(detail,er("Experimental. Lower limits can leave gaps in dense fields. Restart the game to apply.",
                           "Experimental. Limites menores podem deixar falhas em campos densos. Reinicie o jogo para aplicar."));
        }
        else if (!standalone) {
            root = card(patches, "RESOLUTION PATCHES"); // the settings widgets below go into the card
            text(root, "The game renders at:", 14, false);
            resolution = new RadioGroup(this); // retained for diagnostic source compatibility
            Button resolutionChoice=button(root,"Internal resolution · "+chosenResolution(),null);
            resolutionChoice.setOnClickListener(v->{
                String[] labels=new String[RESOLUTIONS.length];int selected=0;
                for(int n=0;n<labels.length;n++){labels[n]=RESOLUTIONS[n][0];if(labels[n].equals(chosenResolution()))selected=n;}
                new ExpeditionDialog(this).setTitle(AppLanguage.text("Internal resolution")).setSingleChoiceItems(labels,selected,(dialog,which)->{
                    prefs.edit().putString("resolution",RESOLUTIONS[which][0]).apply();
                    resolutionChoice.setText(AppLanguage.text("Internal resolution · "+RESOLUTIONS[which][0]));dialog.dismiss();
                }).setNegativeButton("Cancel",null).show();
            });
            note(root,"Changes apply on the next game start.");
            buildPatchOptions(patches);
        } else {
            note(card(patches, "Patches"), "This build uses the original game settings.");
        }
        LinearLayout displayCard = card(home, "DISPLAY & PERFORMANCE");
        android.widget.Switch fullscreen=new android.widget.Switch(this);
        fullscreen.setText(AppLanguage.text("Fullscreen"));fullscreen.setTextColor(0xFFF4EFDF);fullscreen.setMinHeight(dp(54));
        fullscreen.setChecked("1".equals(iniGet("fullscreen")));
        fullscreen.setOnCheckedChangeListener((view,on)->iniPut("fullscreen",on?"1":"0"));displayCard.addView(fullscreen);
        note(displayCard,"Off: original aspect ratio. On: fill the screen.");
        if (!standalone) {
            Button upscaleChoice=button(displayCard,"Upscale · "+upscaleLabel(prefs.getInt("mobile_upscale",0)),null);
            upscaleChoice.setOnClickListener(v->{
                String[] labels={"Off · manual resolution","FSR 3.1 Native AA · 720p","FSR 3.1 Quality · 540p → 720p","FSR 3.1 Balanced · 468p → 720p","FSR 3.1 Performance · 360p → 720p"};
                int[] values={0,1,2,3,4};int selected=0;
                for(int n=0;n<values.length;n++)if(values[n]==prefs.getInt("mobile_upscale",0))selected=n;
                new ExpeditionDialog(this).setTitle(AppLanguage.text("Upscale")).setSingleChoiceItems(labels,selected,(dialog,which)->{
                    prefs.edit().putInt("mobile_upscale",values[which]).apply();
                    upscaleChoice.setText(AppLanguage.text("Upscale · "+upscaleLabel(values[which])));dialog.dismiss();
                }).setNegativeButton("Cancel",null).show();
            });
        }
        button(displayCard,"Performance HUD",v->{
            String[] labels={"Minimal · FPS","Compact · FPS / GPU / CPU / RAM",
                standalone ? "Full · FPS / GPU / CPU / RAM" : "Full · FPS / GPU / CPU / RAM / FSR"};
            int selected=1;try{selected=Integer.parseInt(iniGet("hud_mode"));}catch(Exception ignored){}
            new ExpeditionDialog(this).setTitle(AppLanguage.text("HUD style")).setSingleChoiceItems(labels,selected,(dialog,which)->{iniPut("hud_mode",Integer.toString(which));dialog.dismiss();}).setNegativeButton("Cancel",null).show();
        });
        LinearLayout languageCard=card(config,"LANGUAGE");
        button(languageCard,AppLanguage.summary(this),v->activeDialog=AppLanguage.show(this));
        note(languageCard,"Language changes apply on next game start.");
        {
            root = card(config, ring ? er("TURNIP DRIVER","DRIVER TURNIP") : "GPU DRIVER");
            if (!ring) text(root, "Vulkan driver:", 14, false);
            driverList = new LinearLayout(this);
            driverList.setOrientation(LinearLayout.VERTICAL);
            root.addView(driverList);
            buildDriverList();
            LinearLayout driverRow = row(root);
            button(driverRow, ring ? er("Import ZIP","Importar ZIP") : "Add a package (zip)", v -> {
                Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
                i.addCategory(Intent.CATEGORY_OPENABLE);
                i.setType("*/*");
                i.putExtra(Intent.EXTRA_MIME_TYPES, new String[] {"application/zip", "application/octet-stream"});
                startActivityForResult(i, PICK_DRIVER);
            });
            button(driverRow, ring ? er("Download","Baixar") : "Download...", v -> downloadDriver());
            button(driverRow, ring ? er("Remove","Remover") : "Remove", v -> removeDriver());
            if (ring) note(root,er("Install only trusted ARM64 drivers. Choose TURNIP ELDEN RING to restore the default.",
                "Use apenas drivers ARM64 confiáveis. Se houver falhas, volte para TURNIP ELDEN RING."));
            else if (!spiderMan || hasBundledTurnip())
                text(root, "Use bundled Turnip on Adreno. Custom driver ZIPs need compatibility testing.", 14, false);
        }
        root = displayCard;
        ActivityManager.MemoryInfo memory = new ActivityManager.MemoryInfo();
        ((ActivityManager) getSystemService(ACTIVITY_SERVICE)).getMemoryInfo(memory);
        // An 8 GB device shows ~7.1-7.5 GiB to apps (the G2: 7.15), a 6 GB one ~5.5.
        if (memory.totalMem < (6656L << 20))
            text(root, "Less than 8 GB RAM detected. Android may close the game.", 14, false);
        if (!ring) uncapped = check(root, "Present frames immediately", "uncapped", true);
        showFps = check(root, "Show the frame rate", "show_fps", true);
        if (!ring) {
            text(root, "Frame rate limit:", 14, false);
            fpsLimit = new RadioGroup(this);
            fpsLimit.setOrientation(RadioGroup.HORIZONTAL);
            // Shared with the in-game panel through bbport.ini: what the panel last chose is shown.
            String current = iniGet("fps_limit");
            if (current == null || current.equals("auto")) current = prefs.getString("fps_limit", defaultFpsLimit());
            for (String l : new String[] {"30", "60", "120", "Off"}) {
                RadioButton b = new RadioButton(this);
                b.setText(AppLanguage.text(l));
                b.setId(View.generateViewId());
                b.setTag(l.equals("Off") ? "0" : l);
                fpsLimit.addView(b);
                if (b.getTag().equals(current)) fpsLimit.check(b.getId());
            }
            fpsLimit.setOnCheckedChangeListener((g, id) -> {
                RadioButton b = g.findViewById(id);
                if (b != null) {
                    prefs.edit().putString("fps_limit", (String) b.getTag()).apply();
                    iniPut("fps_limit", (String) b.getTag());
                }
            });
            root.addView(fpsLimit);
            text(root, "Unlimited may affect game speed above 120 FPS.", 14, false);
        }
        root = card(config, "CONTROLS");
        if (ring) {
            final String title = er("Control style", "Estilo dos controles");
            final String[] styles = {er("Custom", "Personalizado"), er("Classic", "Clássico")};
            Button style = button(root, title + "  ·  " + styles["1".equals(iniGet("er_classic")) ? 1 : 0], null);
            style.setOnClickListener(v -> new ExpeditionDialog(this).setTitle(title)
                .setSingleChoiceItems(styles, "1".equals(iniGet("er_classic")) ? 1 : 0, (dialog,n) -> {
                    iniPut("er_classic", Integer.toString(n));
                    style.setText(title + "  ·  " + styles[n]);
                    dialog.dismiss();
                }).setNegativeButton(er("Cancel","Cancelar"),null).show());
        }
        text(root, "On-screen gamepad:", 14, false);
        touchPad = new RadioGroup(this);
        touchPad.setOrientation(RadioGroup.HORIZONTAL);
        String pad = iniGet("touch_pad");
        if (pad == null) pad = prefs.getString("touch_pad", "auto");
        for (String[] o : new String[][] {{"0", "Off"}, {"auto", "Auto"}, {"1", "On"}}) {
            RadioButton b = new RadioButton(this);
            b.setText(AppLanguage.text(o[1]));
            b.setId(View.generateViewId());
            b.setTag(o[0]);
            touchPad.addView(b);
            if (o[0].equals(pad)) touchPad.check(b.getId());
        }
        touchPad.setOnCheckedChangeListener((g, id) -> {
            RadioButton b = g.findViewById(id);
            if (b != null) {
                prefs.edit().putString("touch_pad", (String) b.getTag()).apply();
                iniPut("touch_pad", (String) b.getTag());
            }
        });
        root.addView(touchPad);
        text(root, "Auto: show touch controls when no controller is connected.", 14, false);
        note(root, "Open the menu with its button, a right-edge swipe or L3+R3.");
        if (!ring) {
            root = card(ring ? config : home, "FRAME GENERATION");
            text(root, "LSFG requires your own Lossless.dll.", 14, false);
            button(root, "Import Lossless.dll", v -> {
                Intent pick = new Intent(Intent.ACTION_OPEN_DOCUMENT);
                pick.addCategory(Intent.CATEGORY_OPENABLE);
                pick.setType("*/*");
                startActivityForResult(pick, PICK_LOSSLESS);
            });
            button(root, "LSFG · Off / 2x / 3x / 4x", v -> {
                String[] modes = {"Off", "LSFG 2x", "LSFG 3x", "LSFG 4x"};
                int selected = 0;
                if ("lsfg".equals(iniGet("frame_gen"))) {
                    try { selected = Math.max(1, Math.min(3, Integer.parseInt(iniGet("frame_gen_multiplier")) - 1)); }
                    catch (Exception ignored) { selected = 1; }
                }
                new ExpeditionDialog(this).setTitle(AppLanguage.text("Frame generation"))
                    .setSingleChoiceItems(modes, selected, (dialog, which) -> {
                        if (which > 0 && !new File(files, "Lossless.dll").isFile()) {
                            status("Import your own Lossless.dll first.");
                            dialog.dismiss();
                            return;
                        }
                        iniPut("frame_gen", which == 0 ? "off" : "lsfg");
                        if (which > 0) iniPut("frame_gen_multiplier", Integer.toString(which + 1));
                        status(AppLanguage.text("Frame generation")+" · "+AppLanguage.text(modes[which]));
                        dialog.dismiss();
                    }).setNegativeButton("Cancel", null).show();
            });
            text(root, "Lossless.dll is not included. Frame generation increases GPU and memory usage.", 14, false);
            root = card(config, "ADVANCED");
            text(root, "Additional environment variables (optional):", 14, false);
            extraEnv = new EditText(this);
            extraEnv.setText(prefs.getString("extra_env", ""));
            extraEnv.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
            extraEnv.setMinLines(2);
            root.addView(extraEnv);
        }
        root = page;



        LinearLayout savesCard = card(ring ? home : config, "SAVES");
        if (ring) note(savesCard, er("Gr 1.0.0 uses separate saves. Gr 1.17.0 keeps existing saves. Backups include both.",
            "Gr 1.0.0 usa saves separados. Gr 1.17.0 mantém os saves existentes. O backup inclui as duas versões."));
        note(savesCard, "Back up saves before uninstalling the app.");
        if (ring) {
            button(savesCard,er("Export saves (.zip)","Exportar saves (.zip)"),v->savePicker(true));
            button(savesCard,er("Import saves (.zip)","Importar saves (.zip)"),v->savePicker(false));
        }
        LinearLayout saves = row(savesCard);
        button(saves, "Back up saves", v -> {
            if(busy)return;
            String done = backupSaves();
            status(done != null ? "Saves copied to " + done : "Backing up failed (no saves yet, or no access).");
        });
        button(saves, "Restore saves", v -> restoreSaves());
        LinearLayout helpCard = card(config, "DIAGNOSTICS");
        note(helpCard, "Export the game log to a folder of your choice.");
        button(helpCard, "Export log", v -> LogExport.pick(this));
        if (eldenRingApp()) {
            check(helpCard, er("1.00 instance copies (experimental)", "Cópias de instâncias da 1.00 (experimental)"), "er_instances239", false);
            check(helpCard, "CPU and submission timings (diagnostics)", "er_timing239", false);
            check(helpCard, er("Detailed GPU A/B comparison", "Comparação A/B detalhada da GPU"), "er_pair_timings", false);
            button(helpCard, "Export GPU capture", v -> LogExport.pickCapture(this));
        }
        if (ring) addEldenArt(about,false);
        LinearLayout aboutCard=card(about,appTitle());
        String version="0.2.5";try{version=getPackageManager().getPackageInfo(getPackageName(),0).versionName;}catch(Exception ignored){}
        text(aboutCard,AppLanguage.text("Version")+" "+version,20,true);
        note(aboutCard,"Android port with a Bionic runtime.");
        text(aboutCard,"Fork and modifications:",15,true);
        note(aboutCard,"erickmendes22 · Daedalus Emulator");
        button(aboutCard,"YouTube · @daedalusemulator",v->openLink("https://www.youtube.com/@daedalusemulator"));
        LinearLayout credits=card(about,"Project credits");
        if (!standalone) {
            text(aboutCard,"Base project:",15,true);
            note(aboutCard,"revvv991/uncharted-android · Supermedo/uncharted_pc");
            note(aboutCard,"No game files or Lossless.dll are included.");
            button(aboutCard,"GitHub · Uncharted Daedalus",v->openLink("https://github.com/erickmendes22/uncharted-android"));
            button(credits,"revvv991 · Uncharted Android",v->openLink("https://github.com/revvv991/uncharted-android"));
            button(credits,"Supermedo · uncharted_pc",v->openLink("https://github.com/Supermedo/uncharted_pc"));
            button(credits,"ducvd89 · Bloodborne Android",v->openLink("https://github.com/ducvd89/Bloodborne-Android"));
            button(credits,"RedVorteX-TV · Uncharted-arm",v->openLink("https://github.com/RedVorteX-TV/Uncharted-arm"));
        }
        button(credits,"Licenses and upstream credits",v->showLicenses());
        LinearLayout help=card(about,"CONTROLS");
        note(help,"Left: movement. Right: camera.");
        note(help,"Open the menu with its button, a right-edge swipe or L3+R3.");
        shell.addView(scroll, new LinearLayout.LayoutParams(-1, 0, 1));
        LinearLayout nav = new LinearLayout(this);
        nav.setPadding(dp(8), dp(6), dp(8), dp(6));
        nav.setBackgroundColor(ring?0xFF091916:0xF5101511);
        String[] tabs = {"Home", "Patches", "Settings", "About"};
        if (ring && "pt".equals(AppLanguage.code())) tabs=new String[]{"Início","Patches","Ajustes","Sobre"};
        Button[] navButtons = new Button[4];
        for (int n = 0; n < tabs.length; n++) {
            final int index = n;
            Button item = new Button(this, null, android.R.attr.borderlessButtonStyle);
            item.setText(AppLanguage.text(tabs[n])); item.setAllCaps(false); item.setTextSize(11);
            ExpeditionIcon navIcon=new ExpeditionIcon(n,n==selectedPage?accent:muted);navIcon.setBounds(0,0,dp(22),dp(22));
            item.setCompoundDrawables(null,navIcon,null,null);item.setCompoundDrawablePadding(dp(3));
            item.setMinWidth(0); item.setMinimumWidth(0); item.setPadding(0, dp(12), 0, dp(12));
            item.setTextColor(n == selectedPage ? accent : muted);
            if (ring) {
                item.setPadding(0,dp(6),0,dp(6));
                item.setBackgroundColor(n==selectedPage?0x28E6C37D:Color.TRANSPARENT);
            }
            item.setOnClickListener(v -> {
                selectedPage=index;
                if (extraEnv != null) prefs.edit().putString("extra_env", extraEnv.getText().toString()).apply();
                for (int j = 0; j < pages.length; j++) {
                    pages[j].setVisibility(j == index ? View.VISIBLE : View.GONE);
                    if (ring) navButtons[j].setBackgroundColor(j==index?0x28E6C37D:Color.TRANSPARENT);
                    navButtons[j].setTextColor(j == index ? accent : muted);
                    android.graphics.drawable.Drawable activeIcon=navButtons[j].getCompoundDrawables()[1];
                    if(activeIcon!=null)activeIcon.setColorFilter(j==index?accent:muted,android.graphics.PorterDuff.Mode.SRC_IN);
                }
                scroll.scrollTo(0, 0);
            });
            navButtons[n] = item;
            nav.addView(item, new LinearLayout.LayoutParams(0, dp(ring?58:68), 1));
        }
        shell.addView(nav);
        styleChildren(shell);
        shell.setOnApplyWindowInsetsListener((view,insets)->{
            android.graphics.Insets bars=insets.getInsets(android.view.WindowInsets.Type.systemBars());
            view.setPadding(bars.left,bars.top,bars.right,bars.bottom);return insets;
        });
        setContentView(shell);shell.requestApplyInsets();
    }

    private static String er(String english,String portuguese) {
        return "pt".equals(AppLanguage.code()) ? portuguese : AppLanguage.text(english);
    }

    private int grassLimit() {
        int value=prefs.getInt("er_grass234",4096);
        return EldenGrass.normalize(value);
    }

    private void erPatch(LinearLayout group,PatchRecipe.EldenEffect patch,String pt) {
        check(group,er(patch.label,pt),patch.preference,false);
    }

    private void addEldenArt(LinearLayout parent,boolean side) {
        android.widget.FrameLayout hero=new android.widget.FrameLayout(this);
        GradientDrawable frame=new GradientDrawable();
        frame.setColor(0xFF0D211D);
        frame.setCornerRadius(dp(16));
        hero.setBackground(frame);
        hero.setClipToOutline(true);
        android.widget.ImageView art=new android.widget.ImageView(this);
        art.setScaleType(android.widget.ImageView.ScaleType.CENTER_CROP);
        try (InputStream in=getAssets().open("elden_landscape.webp")) {
            if (landscapeArt==null) landscapeArt=android.graphics.BitmapFactory.decodeStream(in);
            art.setImageBitmap(landscapeArt);
        } catch(IOException ignored) {}
        hero.addView(art,new android.widget.FrameLayout.LayoutParams(-1,-1));
        LinearLayout titles=new LinearLayout(this);
        titles.setOrientation(LinearLayout.VERTICAL);
        titles.setGravity(android.view.Gravity.BOTTOM);
        titles.setBackground(new GradientDrawable(GradientDrawable.Orientation.TOP_BOTTOM,
            new int[]{0x00051815,0x00051815,0xEB04120F}));
        titles.setPadding(dp(18),dp(10),dp(12),dp(17));
        TextView overline=text(titles,"DAEDALUS",11,true);
        overline.setLetterSpacing(.29f);
        overline.setTextColor(accent);
        TextView title=text(titles,"ELDEN RING",30,false);
        title.setLetterSpacing(.065f);
        title.setTypeface(Typeface.SERIF);
        title.setTextColor(0xFFFFE6AA);
        title.setShadowLayer(5,0,2,Color.BLACK);
        title.setSingleLine();
        title.setAutoSizeTextTypeUniformWithConfiguration(15,32,1,android.util.TypedValue.COMPLEX_UNIT_SP);
        hero.addView(titles,new android.widget.FrameLayout.LayoutParams(-1,-1));
        LinearLayout.LayoutParams lp=new LinearLayout.LayoutParams(side?0:-1,dp(side?210:172),side?1.15f:0f);
        lp.topMargin=dp(12);
        if(side) lp.rightMargin=dp(14);
        parent.addView(hero,lp);
    }

    private void addUnchartedArtwork(LinearLayout home) {
        android.widget.FrameLayout hero = new android.widget.FrameLayout(this);
        android.widget.ImageView artwork = new android.widget.ImageView(this);
        artwork.setScaleType(android.widget.ImageView.ScaleType.CENTER_CROP);
        try (java.io.InputStream in = getAssets().open("art/hero.png")) {
            android.graphics.BitmapFactory.Options options = new android.graphics.BitmapFactory.Options();
            options.inSampleSize = 2;
            artwork.setImageBitmap(android.graphics.BitmapFactory.decodeStream(in,null,options));
        } catch (IOException ignored) {}
        hero.addView(artwork,new android.widget.FrameLayout.LayoutParams(-1,-1));
        TextView caption = new TextView(this);
        caption.setText(AppLanguage.text("THE NATHAN DRAKE COLLECTION\nUNCHARTED DAEDALUS"));
        caption.setTextColor(0xFFF3DCA6);
        caption.setTextSize(15);
        caption.setTypeface(Typeface.DEFAULT_BOLD);
        caption.setGravity(android.view.Gravity.BOTTOM);
        caption.setPadding(dp(18),dp(16),dp(18),dp(16));
        caption.setBackground(new GradientDrawable(GradientDrawable.Orientation.TOP_BOTTOM,
            new int[]{0x0015110C,0xE615110C}));
        hero.addView(caption,new android.widget.FrameLayout.LayoutParams(-1,-1));
        home.addView(hero,new LinearLayout.LayoutParams(-1,dp(210)));
    }

    private final class ExpeditionDialog extends android.app.AlertDialog.Builder {
        ExpeditionDialog(android.content.Context context) { super(context); }
        @Override public android.app.AlertDialog.Builder setSingleChoiceItems(CharSequence[] labels,int checked,android.content.DialogInterface.OnClickListener listener) {
            CharSequence[] translated=new CharSequence[labels.length];for(int i=0;i<labels.length;i++)translated[i]=AppLanguage.text(labels[i]);
            return super.setSingleChoiceItems(translated,checked,listener);
        }
        @Override public android.app.AlertDialog.Builder setNegativeButton(CharSequence label,android.content.DialogInterface.OnClickListener listener) {return super.setNegativeButton(AppLanguage.text(label),listener);}
        @Override public android.app.AlertDialog.Builder setPositiveButton(CharSequence label,android.content.DialogInterface.OnClickListener listener) {return super.setPositiveButton(AppLanguage.text(label),listener);}
        @Override public android.app.AlertDialog show() {
            android.app.AlertDialog dialog = super.show();
            activeDialog=dialog;
            if (dialog.getWindow() != null) {
                GradientDrawable background = new GradientDrawable();
                background.setColor(0xFF191F19); background.setCornerRadius(dp(22));
                background.setStroke(dp(1), 0xFF62563D);
                dialog.getWindow().setBackgroundDrawable(background);
            }
            for (int which : new int[] {-1, -2, -3}) {
                Button action = dialog.getButton(which);
                if (action != null) { action.setTextColor(accent); action.setMinHeight(dp(48)); }
            }
            return dialog;
        }
    }

    private void styleChildren(View view) {
        if (view instanceof RadioButton) {
            RadioButton radio = (RadioButton)view;
            radio.setTextColor(0xFFF4EFDF);
            radio.setButtonTintList(ColorStateList.valueOf(accent));
        } else if (view instanceof CheckBox) {
            CheckBox check = (CheckBox)view;
            check.setTextColor(0xFFF4EFDF);
            check.setButtonTintList(ColorStateList.valueOf(accent));
        } else if (view instanceof EditText) {
            ((EditText)view).setTextColor(0xFFF4EFDF);
            ((EditText)view).setHintTextColor(muted);
            view.setBackgroundTintList(ColorStateList.valueOf(accent));
        }
        if (view instanceof ViewGroup) {
            ViewGroup group = (ViewGroup)view;
            for (int i = 0; i < group.getChildCount(); i++) styleChildren(group.getChildAt(i));
        }
    }

    private void installPkg(boolean update) { installPkg(update?1:0); }
    private void installPkg(int mode) {
        if(busy||pkgInstaller.busy())return;
        if(!Environment.isExternalStorageManager()){
            pendingPkg=mode;
            startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,Uri.parse("package:"+getPackageName())));
            return;
        }
        pkgInstaller.pick(mode);
    }

    // ---- the game folder ----

    private String folder() {
        return prefs.getString("game_dir", "");
    }

    private void setFolder(String path) {
        while (path.length() > 1 && path.endsWith("/")) path = path.substring(0, path.length() - 1);
        prefs.edit().putString("game_dir", path).apply();
    }

    private String[][] gamesIn(String dir) {
        if (eldenRingApp()) return ELDEN_RING;
        if (spiderManApp() || (!dir.isEmpty() && new File(dir, "asset_archive").isDirectory()))
            return SPIDER_MAN;
        return GAMES;
    }

    private void findSpiderManFolder() {
        File games = new File(Environment.getExternalStorageDirectory(), "PS4Games");
        File[] matches = games.listFiles(dir -> new File(dir, "asset_archive/toc").isFile()
            && new File(dir, "asset_archive/dag").isFile() && new File(dir, "eboot.bin").isFile());
        if (matches != null && matches.length == 1) setFolder(matches[0].getAbsolutePath());
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if(LogExport.result(this,request,result,data))return;
        if(pkgInstaller!=null&&pkgInstaller.result(request,result,data))return;
        if (result != RESULT_OK || data == null || data.getData() == null) return;
        if(request==81||request==82){
            Uri uri=data.getData();
            if(request==81)transferSaves(uri,true);
            else new android.app.AlertDialog.Builder(this).setTitle(er("Import saves","Importar saves"))
                .setMessage(er("Replace the save profiles in the ZIP? Current profiles will be backed up first.",
                    "Substituir os perfis presentes no ZIP? Os perfis atuais serão guardados antes da troca."))
                .setNegativeButton(android.R.string.cancel,null)
                .setPositiveButton(android.R.string.ok,(dialog,which)->transferSaves(uri,false)).show();
            return;
        }
        if (request == PICK_LOSSLESS) {
            status("Importing Lossless.dll ...");
            new Thread(() -> {
                File tmp = new File(files, "Lossless.dll.import");
                try (InputStream in = getContentResolver().openInputStream(data.getData());
                     OutputStream out = new FileOutputStream(tmp)) {
                    if (in == null) throw new IOException("cannot open selected file");
                    int first = in.read(), second = in.read();
                    if (first != 'M' || second != 'Z') throw new IOException("not a Windows DLL (missing MZ header)");
                    out.write(first); out.write(second);
                    long total = 2;
                    byte[] buf = new byte[65536];
                    for (int n; (n = in.read(buf)) != -1;) {
                        if ((total += n) > (128L << 20)) throw new IOException("DLL exceeds 128 MB");
                        out.write(buf, 0, n);
                    }
                } catch (Exception ex) {
                    tmp.delete(); status("DLL import failed: " + ex.getMessage()); return;
                }
                try {
                    java.nio.file.Files.move(tmp.toPath(), new File(files, "Lossless.dll").toPath(),
                        java.nio.file.StandardCopyOption.REPLACE_EXISTING, java.nio.file.StandardCopyOption.ATOMIC_MOVE);
                    status("Lossless.dll imported. Select LSFG to enable frame generation.");
                } catch (Exception ex) { tmp.delete(); status("DLL import failed: " + ex.getMessage()); }
            }, "Lossless import").start();
            return;
        }
        if (request == PICK_DRIVER) {
            Uri uri = data.getData();
            status("Installing the driver package ...");
            new Thread(() -> {
                try (InputStream in = getContentResolver().openInputStream(uri)) {
                    String name = installDriver(in, "driver");
                    prefs.edit().putString("driver", "pkg:" + name).apply();
                    runOnUiThread(this::buildDriverList);
                    status("Driver package installed and selected: " + name);
                } catch (Exception e) {
                    status("Installing the package failed: " + e.getMessage());
                }
            }).start();
            return;
        }
        if (request != PICK_FOLDER) return;
        String path = treeToPath(data.getData());
        if (path == null) status("That folder is not on the device's own storage or SD card: type its path instead.");
        else setFolder(path);
        refresh();
    }

    /** A folder picked with ACTION_OPEN_DOCUMENT_TREE as a file path (the native loader opens
     *  files by path): "primary:x" is internal storage, "XXXX-XXXX:x" a volume under /storage. */
    private static String treeToPath(Uri tree) {
        if (!"com.android.externalstorage.documents".equals(tree.getAuthority())) return null;
        String id = DocumentsContract.getTreeDocumentId(tree);
        int colon = id.indexOf(':');
        if (colon < 0) return null;
        String volume = id.substring(0, colon), rest = id.substring(colon + 1);
        String base = volume.equals("primary") ? Environment.getExternalStorageDirectory().getAbsolutePath()
                                               : "/storage/" + volume;
        return rest.isEmpty() ? base : base + "/" + rest;
    }

    /** What is missing in the selected game's content layout. */
    private String problems(String dir) {
        // FEXCore manages memory in 4 KB pages (FEX_PAGE_SIZE); a kernel with 16 KB pages refuses it.
        long page = Os.sysconf(OsConstants._SC_PAGESIZE);
        if (page != 4096)
            return "This device uses " + page / 1024 + " KB memory pages: the x86-64 emulation (FEX) needs 4 KB pages.";
        if (dir.isEmpty()) return "Choose the folder of your decrypted game.";
        if (!new File(dir).isDirectory()) return "Not a folder the app can open: " + dir;
        List<String> missing = new ArrayList<>();
        String[][] games = gamesIn(dir);
        for (String[] g : games)
            if (!new File(dir, g[1]).isFile()) missing.add(g[1]);
        for (String m : MODULES)
            if (!new File(dir, m).isFile()) missing.add(m);
        if (games == ELDEN_RING && !new File(dir, ELDEN_RING_WEB_API).isFile())
            missing.add(ELDEN_RING_WEB_API);
        if (games == SPIDER_MAN) {
            for (String path : new String[]{"pkg_settings.set", "asset_archive/toc", "asset_archive/dag"}) {
                File file = new File(dir, path);
                if (!file.isFile() || !file.canRead() || file.length() == 0) missing.add(path);
            }
        }
        if (!missing.isEmpty()) return "Missing in the folder: " + String.join(", ", missing);
        if (games == ELDEN_RING) {
            if(new File(dir,".er-incomplete").exists())return er("Incomplete installation. Reapply the update or choose a complete game.","Instalação incompleta. Reaplique a atualização ou escolha um jogo completo.");
            String titleId = sfoValue(dir, "TITLE_ID");
            if (!EldenFiles.supportedTitle(titleId))
                return "Choose a folder with an Elden Ring PS4 copy.";
        }
        return null;
    }

    /** The stamp of a preparation: the folder and its executables' sizes and times. */
    private String stamp(String dir) {
        StringBuilder b = new StringBuilder(dir).append('\n');
        String[][] games = gamesIn(dir);
        for (String[] g : games) {
            File f = new File(dir, g[1]);
            b.append(g[1]).append(' ').append(f.length()).append(' ').append(f.lastModified()).append('\n');
        }
        if (games == SPIDER_MAN || games == ELDEN_RING)
            for (String path : MODULES) {
                File f = new File(dir, path);
                b.append(path).append(' ').append(f.length()).append(' ').append(f.lastModified()).append('\n');
            }
        if (games == ELDEN_RING) {
            b.append("ER-dual-035\n");
            File f = new File(dir, ELDEN_RING_WEB_API);
            b.append(ELDEN_RING_WEB_API).append(' ').append(f.length()).append(' ').append(f.lastModified()).append('\n');
        }
        return b.toString();
    }

    private boolean prepared() {
        String dir = folder();
        if (dir.isEmpty()) return false;
        for (String[] g : gamesIn(dir)) {
            File out = g[2].isEmpty() ? files : new File(files, g[2]);
            if (!new File(out, "boot-linked.bin").isFile() || !new File(out, "content.bin").isFile()) return false;
        }
        if (eldenRingApp()) {
            String gr = readText(new File(files, "elden-version.txt")).trim();
            if (!"Elden Ring Gr 1.0.0".equals(gr) && !"Elden Ring Gr 1.17.0".equals(gr)) return false;
        }
        return stamp(dir).equals(readText(new File(files, "prepared.txt")));
    }

    private void refresh() {
        boolean access = Environment.isExternalStorageManager();
        if (access && spiderManApp() && folder().isEmpty()) findSpiderManFolder();
        String dir = folder();
        if (eldenCover!=null) {
            String path=access && !dir.isEmpty()?new File(dir,"sce_sys/icon0.png").getAbsolutePath():"";
            if(!path.equals(coverPath)) {
                coverPath=path;
                android.widget.ImageView target=eldenCover;
                target.setVisibility(View.GONE);
                target.setImageDrawable(null);
                if(!path.isEmpty()) new Thread(()->{
                    android.graphics.BitmapFactory.Options opts=new android.graphics.BitmapFactory.Options();
                    opts.inJustDecodeBounds=true;
                    android.graphics.BitmapFactory.decodeFile(path,opts);
                    if(opts.outWidth<=0 || opts.outHeight<=0 || opts.outWidth>8192 || opts.outHeight>8192)return;
                    opts.inJustDecodeBounds=false;
                    opts.inSampleSize=1;
                    while(Math.max(opts.outWidth,opts.outHeight)/opts.inSampleSize>256)opts.inSampleSize*=2;
                    android.graphics.Bitmap icon=android.graphics.BitmapFactory.decodeFile(path,opts);
                    if(icon!=null) runOnUiThread(()->{
                        if(!isDestroyed() && target==eldenCover && path.equals(coverPath)){
                            target.setImageBitmap(icon);
                            target.setVisibility(View.VISIBLE);
                        }
                    });
                },"EldenCover").start();
            }
        }
        gameSelect.setVisibility(gamesIn(dir) == GAMES ? View.VISIBLE : View.GONE);
        accessButton.setVisibility(access ? View.GONE : View.VISIBLE);
        folderText.setText(AppLanguage.text(dir.isEmpty() ? "(none)" : dir));
        String problem = access ? problems(dir) : "Allow the app to read all files first (the game's folder is opened by path).";
        if (problem == null) {
            // (APP_VER is the base game's even when the folder has the patched executables.)
            String title = sfoValue(dir, "TITLE"), id = sfoValue(dir, "TITLE_ID");
            folderInfo.setText(AppLanguage.text((title != null ? title : "?") + "  " + (id != null ? id : "?")));
        } else {
            folderInfo.setText(AppLanguage.text(problem));
        }
        if (homeFolderInfo != null) {
            homeAccessButton.setVisibility(access ? View.GONE : View.VISIBLE);
            String details = dir;
            if (problem == null && eldenRingApp() && prepared()) {
                String version = readText(new File(files, "elden-version.txt")).trim();
                if (!version.isEmpty()) details = version + "  ·  APP_VER " +
                    sfoValue(dir, "APP_VER") + "\n" + dir;
            }
            homeFolderInfo.setText(problem == null ? details : AppLanguage.text(problem));
        }
        playButton.setEnabled(problem == null && !busy);
    }

    private void status(String s) {
        runOnUiThread(() -> statusText.setText(AppLanguage.text(s)));
    }

    // ---- preparing ----

    private void prepare(boolean thenPlay) {
        String dir = folder();
        String problem = problems(dir);
        if (problem != null) {
            status(problem);
            return;
        }
        busy = true;
        refresh();
        new Thread(() -> {
            String error = null;
            String verifiedVersion = null;
            if (eldenRingApp()) {
                File stampFile = new File(files, "prepared.txt");
                if (stampFile.exists() && !stampFile.delete()) error = "Cannot reset preparation";
            }
            for (String[] g : gamesIn(dir)) {
                if (error != null) break;
                File out = g[2].isEmpty() ? files : new File(files, g[2]);
                out.mkdirs();
                status("Preparing " + g[1] + " ...");
                error = prepareGame(dir, g[1], out.getAbsolutePath(), eldenRingApp());
                if (error == null && eldenRingApp()) {
                    verifiedVersion = EldenGrass.verifyPrepared(new File(dir, g[1]), out);
                    if (verifiedVersion == null) error = PatchRecipe.eldenFailure;
                }
                if (error != null) {
                    error = g[1] + ": " + error;
                    break;
                }
            }
            if (error == null) {
                try {
                    if (verifiedVersion != null)
                        writeText(new File(files, "elden-version.txt"), verifiedVersion);
                    writeText(new File(files, "prepared.txt"), stamp(dir));
                } catch (java.io.UncheckedIOException failure) {
                    error = failure.getMessage();
                }
            }
            final String failure = error;
            runOnUiThread(() -> {
                busy = false;
                statusText.setText(AppLanguage.text(failure == null ? "The game's files are ready." : "Preparing failed: " + failure));
                refresh();
                if (failure == null && thenPlay) play();
            });
        }).start();
    }

    // ---- playing ----

    /** The chosen size, "WxH" (the old "native" setting maps to 1920x1080). */
    private String chosenResolution() {
        return prefs.getString("resolution", prefs.getBoolean("native", false) ? "1920x1080" : "1280x720");
    }

    private String eldenRingResolution() {
        String selected = prefs.getString("elden_resolution", "1280x720");
        return PatchRecipe.ELDEN_RESOLUTIONS.contains(selected) ? selected : "1280x720";
    }

    private String spiderManResolution() {
        return prefs.getInt("spider_man_resolution", 720) == 900 ? "1600x900" : "1280x720";
    }

    private void buildSpiderManPatchOptions(LinearLayout page) {
        LinearLayout resolutionCard = card(page, "RESOLUTION PATCHES");
        RadioGroup choices = new RadioGroup(this);
        choices.setOrientation(RadioGroup.HORIZONTAL);
        for (int height : new int[]{720, 900}) {
            RadioButton choice = new RadioButton(this);
            choice.setText(height == 720 ? "720p · 1280×720" : "900p · 1600×900");
            choice.setId(View.generateViewId());
            choice.setTag(height);
            choices.addView(choice, new RadioGroup.LayoutParams(0, dp(48), 1));
            if (height == prefs.getInt("spider_man_resolution", 720)) choices.check(choice.getId());
        }
        choices.setOnCheckedChangeListener((group, id) -> {
            RadioButton choice = group.findViewById(id);
            if (choice != null) prefs.edit().putInt("spider_man_resolution", (int)choice.getTag()).apply();
        });
        resolutionCard.addView(choices);
        note(resolutionCard, "Changes apply on the next game start.");

        LinearLayout options = card(page, "Optional patches");
        try {
            JSONArray patches = new JSONObject(readAsset(SPIDER_MAN_PATCHES)).getJSONArray("patches");
            for (int i = 0; i < patches.length(); i++) {
                JSONObject patch = patches.getJSONObject(i);
                if (patch.has("height")) continue;
                check(options, patch.getString("label"), "spider_man_patch_" + patch.getString("id"), false);
                note(options, patch.getString("note"));
            }
        } catch (org.json.JSONException | NullPointerException error) {
            note(options, "Patch catalog unavailable.");
        }
    }

    /** Whether a recipe fits the prepared executable: every write's original bytes hash as the
     *  recipe says (another version of the game has other bytes there). */
    private boolean recipeFits(String recipe, File boot) {
        return makePreset(recipe, boot, 1280, 720) != null;
    }

    /** The BBPATCH2 preset for WxH from a recipe asset and the prepared executable
     *  (boot-linked.bin: the image is the file's tail), as scripts/g2/recipe_from_preset.py makes
     *  it: a write is the executable's own bytes with the recipe's edits and its resolution fields
     *  (W, H, W/8, H/4) put in; writes marked below_1080p are left out at 1920x1080. Null when a
     *  write's original bytes do not hash as the recipe says. */
    private byte[] makeBasePreset(String recipe, File boot, int width, int height) {
        String text = readAsset(recipe);
        if (text == null) return null;
        try {
            return PatchRecipe.build(new JSONObject(text), boot, width, height);
        } catch (org.json.JSONException e) {
            return null;
        }
    }

    private String upscaleLabel(int mode) {
        return UpscalePreset.label(mode);
    }

    private void effectSwitch(LinearLayout parent,String title,String subtitle,String key) {
        LinearLayout line=new LinearLayout(this);line.setGravity(android.view.Gravity.CENTER_VERTICAL);line.setPadding(0,dp(9),0,dp(9));
        LinearLayout labels=new LinearLayout(this);labels.setOrientation(LinearLayout.VERTICAL);
        TextView name=text(labels,title,15,true);name.setPadding(0,0,0,0);

        line.addView(labels,new LinearLayout.LayoutParams(0,ViewGroup.LayoutParams.WRAP_CONTENT,1));
        Button state=new Button(this,null,android.R.attr.borderlessButtonStyle);
        state.setAllCaps(false);state.setTextSize(13);state.setMinWidth(0);state.setMinimumWidth(0);
        state.setPadding(dp(8),0,dp(8),0);
        Runnable update=()->{
            boolean enabled=!prefs.getBoolean(key,false);
            state.setText(AppLanguage.text(enabled?"Enabled":"Disabled"));
            state.setContentDescription(AppLanguage.text(title)+": "+AppLanguage.text(enabled?"Enabled in game":"Disabled in game"));
            state.setTextColor(enabled?accent:0xFFB0AAA0);
            GradientDrawable bg=new GradientDrawable();bg.setCornerRadius(dp(10));
            bg.setColor(enabled?0x333D3321:0xFF222522);bg.setStroke(dp(1),enabled?accent:0xFF555B54);state.setBackground(bg);
        };
        state.setOnClickListener(v->{
            String[] choices={"Enabled in game","Disabled in game"};
            new ExpeditionDialog(this).setTitle(AppLanguage.text(title)).setSingleChoiceItems(choices,prefs.getBoolean(key,false)?1:0,(dialog,which)->{
                prefs.edit().putBoolean(key,which==1).apply();update.run();dialog.dismiss();
            }).setNegativeButton("Cancel",null).show();
        });
        update.run();line.addView(state,new LinearLayout.LayoutParams(dp(100),dp(44)));
        parent.addView(line);
        View divider=new View(this);divider.setBackgroundColor(0x225F553A);parent.addView(divider,new LinearLayout.LayoutParams(-1,dp(1)));
    }

    private void buildPatchOptions(LinearLayout parent) {
        LinearLayout shadows=card(parent,"SHADOWS");
        Button shadowChoice=button(shadows,"Shadow quality · "+new String[]{"Original","Reduced","Minimum"}[prefs.getInt("shadow_cascades",0)],null);
        shadowChoice.setOnClickListener(v->{String[] labels={"Original","Reduced · 2 cascades","Minimum · 1 cascade"};
            new ExpeditionDialog(this).setTitle(AppLanguage.text("Shadow quality")).setSingleChoiceItems(labels,prefs.getInt("shadow_cascades",0),(dialog,which)->{
                prefs.edit().putInt("shadow_cascades",which).apply();shadowChoice.setText(AppLanguage.text("Shadow quality · "+labels[which]));dialog.dismiss();
            }).setNegativeButton("Cancel",null).show();
        });
        LinearLayout lighting=card(parent,"LIGHTING & ATMOSPHERE");
        note(lighting,"Enabled keeps the effect. Disabled removes it.");
        effectSwitch(lighting,"Water reflections","Reflections on water surfaces","patch_Disable water reflections");
        effectSwitch(lighting,"Ambient occlusion","Contact shading · SSAO","patch_Disable SSAO");
        effectSwitch(lighting,"Fog","Atmospheric haze","patch_Disable fog");
        effectSwitch(lighting,"Volumetric lights","Visible light shafts","patch_Disable volumetric lights");
        effectSwitch(lighting,"Dynamic lights","Local lighting effects","patch_Disable dynamic lights");
        effectSwitch(lighting,"Sunlight occlusion","Shading from sunlight","patch_Disable sunlight ambient occlusion");
        LinearLayout image=card(parent,"IMAGE & EFFECTS");
        effectSwitch(image,"Motion blur","Blur during movement","patch_Disable motion blur");
        effectSwitch(image,"Depth of field","Background focus effects","patch_Disable depth of field");
        effectSwitch(image,"Bloom","Glow around bright areas","patch_Disable bloom");
        effectSwitch(image,"Anti-aliasing","The game's original edge smoothing","patch_Disable anti-aliasing");
        effectSwitch(image,"Texture filtering","Anisotropic filtering","patch_Disable anisotropic filtering");
        effectSwitch(image,"Full draw distance","Off: use the reduced 40 m patch","patch_Draw distance: 40 m (extreme)");
        LinearLayout startup=card(parent,"STARTUP");
        effectSwitch(startup,"Intro videos","Off: skip the opening logos","patch_Skip startup logos");
        note(startup,"Applies on next start when compatible with the installed game.");
    }

    /** Merge existing recipes with independently validated Bachata batches. No game bytes are changed on disk. */
    private byte[] makePreset(String recipe, File boot, int width, int height) {
        byte[] nativePreset = makeBasePreset(recipe, boot, width, height);
        try (RandomAccessFile file = new RandomAccessFile(boot, "r")) {
            byte[] head = new byte[16]; file.readFully(head);
            long imageSize = ByteBuffer.wrap(head, 8, 8).order(ByteOrder.LITTLE_ENDIAN).getLong();
            long imageAt = file.length() - imageSize;
            if (imageSize < 0 || imageAt < 16) return nativePreset;
            final long base = 0x400000L;
            List<long[]> places = new ArrayList<>();
            List<byte[]> data = new ArrayList<>();
            if (nativePreset != null) {
                ByteBuffer b = ByteBuffer.wrap(nativePreset).order(ByteOrder.LITTLE_ENDIAN);
                b.position(16); long count = b.getLong();
                for (long i = 0; i < count; i++) {
                    long address = b.getLong(); int size = Math.toIntExact(b.getLong());
                    byte[] bytes = new byte[size]; b.get(bytes);
                    places.add(new long[] {address, size}); data.add(bytes);
                }
            }
            String elf = new JSONObject(readAsset(recipe)).getString("executable");
            JSONArray catalog = new JSONObject(readAsset("recipes/bachata.json")).getJSONArray("patches");
            java.util.Map<String, List<JSONObject>> groups = new java.util.LinkedHashMap<>();
            for (int i = 0; i < catalog.length(); i++) {
                JSONObject patch = catalog.getJSONObject(i);
                if (!elf.equals(patch.getString("elf"))) continue;
                String name = patch.getString("name");
                boolean resolution = name.startsWith("Resolution:");
                boolean wanted = resolution ? nativePreset == null && height < 1080 && name.startsWith("Resolution: " + height + "p ")
                    : name.startsWith("Shadows: 2") ? prefs.getInt("shadow_cascades", 0) == 1
                    : name.startsWith("Shadows: 1") ? prefs.getInt("shadow_cascades", 0) == 2
                    : prefs.getBoolean("patch_" + name, false);
                if (wanted) groups.computeIfAbsent(name, key -> new ArrayList<>()).add(patch);
            }
            boolean resolutionReady = nativePreset != null || height == 1080;
            MessageDigest sha = MessageDigest.getInstance("SHA-256");
            for (java.util.Map.Entry<String, List<JSONObject>> group : groups.entrySet()) {
                JSONObject match = null; int matches = 0;
                for (JSONObject patch : group.getValue()) {
                    boolean fits = true; JSONArray writes = patch.getJSONArray("writes");
                    for (int j = 0; j < writes.length(); j++) {
                        JSONObject write = writes.getJSONObject(j);
                        long offset = Long.decode(write.getString("address")) - base;
                        int length = write.getInt("length");
                        if (offset < 0 || length <= 0 || offset > imageSize - length) { fits = false; break; }
                        byte[] original = new byte[length]; file.seek(imageAt + offset); file.readFully(original);
                        if (!hex(sha.digest(original)).equals(write.getString("sha256"))) { fits = false; break; }
                    }
                    if (fits) { match = patch; matches++; }
                }
                if (matches != 1) {
                    android.util.Log.w("Patches", elf + ": " + group.getKey() + " skipped (" + matches + " matching versions)");
                    continue;
                }
                JSONArray writes = match.getJSONArray("writes");
                List<long[]> batchPlaces = new ArrayList<>(); List<byte[]> batchData = new ArrayList<>();
                boolean conflict = false;
                for (int j = 0; j < writes.length(); j++) {
                    JSONObject write = writes.getJSONObject(j);
                    long offset = Long.decode(write.getString("address")) - base;
                    byte[] bytes = unhex(write.getString("bytes"));
                    if (bytes.length != write.getInt("length")) { conflict = true; break; }
                    for (long[] range : places)
                        if (offset < range[0] + range[1] && range[0] < offset + bytes.length) conflict = true;
                    for (long[] range : batchPlaces)
                        if (offset < range[0] + range[1] && range[0] < offset + bytes.length) conflict = true;
                    batchPlaces.add(new long[] {offset, bytes.length}); batchData.add(bytes);
                }
                if (!conflict) {
                    places.addAll(batchPlaces); data.addAll(batchData);
                    if (group.getKey().startsWith("Resolution:")) resolutionReady = true;
                    android.util.Log.i("Patches", elf + ": " + group.getKey() + " verified and enabled");
                }
            }
            if (!resolutionReady) return null; // never label an unpatched native render as low resolution
            int total = 24;
            for (byte[] bytes : data) total = Math.addExact(total, 16 + bytes.length);
            ByteBuffer out = ByteBuffer.allocate(total).order(ByteOrder.LITTLE_ENDIAN);
            out.put("BBPATCH2".getBytes("US-ASCII")).putLong(base).putLong(places.size());
            for (int i = 0; i < places.size(); i++) out.putLong(places.get(i)[0]).putLong(data.get(i).length).put(data.get(i));
            return out.array();
        } catch (Exception ex) {
            android.util.Log.w("Patches", "Catalog: " + ex.getMessage());
            return nativePreset;
        }
    }

    /** The CPUs of every cluster but the slowest (the port's GPU threads: BB_RENDER_CPUS), when
     *  the slowest is little cores (under 3/4 of the fastest clock; the G2's run at 0.68). Else
     *  none: on a Snapdragon 8 Elite (2 + 6 big cores, 0.79) it put them all on two (issue #8). */
    private static String fastCpus() {
        List<Integer> cpus = new ArrayList<>();
        List<Long> freqs = new ArrayList<>();
        for (int i = 0; i < 64; i++) {
            String f = readText(new File("/sys/devices/system/cpu/cpu" + i + "/cpufreq/cpuinfo_max_freq")).trim();
            if (f.isEmpty()) {
                if (!new File("/sys/devices/system/cpu/cpu" + i).exists()) break;
                continue;
            }
            cpus.add(i);
            freqs.add(Long.parseLong(f));
        }
        if (cpus.isEmpty()) return null;
        long slowest = Long.MAX_VALUE, fastest = 0;
        for (long f : freqs) {
            slowest = Math.min(slowest, f);
            fastest = Math.max(fastest, f);
        }
        if (slowest * 4 >= fastest * 3) return null;
        StringBuilder b = new StringBuilder();
        for (int i = 0; i < cpus.size(); i++)
            if (freqs.get(i) > slowest) b.append(b.length() > 0 ? "," : "").append(cpus.get(i));
        return b.length() > 0 ? b.toString() : null;
    }

    /** 60 whatever the display does: at 120 a phone's GPU falls behind and the game runs
     *  ahead of it (issue #5); 120 stays a choice. */
    private String defaultFpsLimit() {
        return "60";
    }

    /** The port's settings file (bbport.ini, BB_CONFIG): the in-game panel writes it; the
     *  launcher reads and sets the keys it shares with the panel. */
    private File iniFile() {
        return new File(files, "bbport.ini");
    }

    private String iniGet(String key) {
        File f = iniFile();
        if (!f.exists()) return null;
        try {
            for (String line : new String(java.nio.file.Files.readAllBytes(f.toPath()), "UTF-8").split("\n")) {
                int eq = line.indexOf('=');
                if (eq > 0 && line.substring(0, eq).trim().equals(key)) return line.substring(eq + 1).trim();
            }
        } catch (java.io.IOException e) { }
        return null;
    }

    private void iniPut(String key, String value) {
        File f = iniFile();
        StringBuilder out = new StringBuilder();
        boolean done = false;
        try {
            if (f.exists())
                for (String line : new String(java.nio.file.Files.readAllBytes(f.toPath()), "UTF-8").split("\n")) {
                    int eq = line.indexOf('=');
                    if (eq > 0 && line.substring(0, eq).trim().equals(key)) {
                        if (!done) out.append(key).append('=').append(value).append('\n');
                        done = true;
                    } else if (!line.trim().isEmpty()) {
                        out.append(line.trim()).append('\n');
                    }
                }
        } catch (java.io.IOException e) { }
        if (!done) out.append(key).append('=').append(value).append('\n');
        writeText(f, out.toString());
    }

    private void play() {
        try {
            launchGame();
        } catch (java.io.UncheckedIOException failure) {
            LogExport.start(this);
            LogExport.startupFailure(this, "Writing the game startup files", failure);
            status(failure.getMessage());
        }
    }

    private final EldenCpuMonitor monitor=new EldenCpuMonitor();
    @Override protected void onPause(){
        monitor.stop();
        super.onPause();
    }
    private void launchGame() {
        if(!Environment.isExternalStorageManager()){requestStorageAccess();return;}
        if (standaloneApp()) {
            String problem = problems(folder());
            if (problem != null) {
                status(problem);
                return;
            }
        }
        if (!prepared()) {
            prepare(true);
            return;
        }
        if (extraEnv != null) prefs.edit().putString("extra_env", extraEnv.getText().toString()).apply();
        String dir = folder(), d = files.getAbsolutePath();
        String[][] games = gamesIn(dir);
        boolean spiderman = games == SPIDER_MAN;
        boolean standalone = games != GAMES;
        String selected = standalone ? games[0][0] : prefs.getString("selected_game", "u1");
        int upscale = standalone ? 0 : prefs.getInt("mobile_upscale", 0);
        final boolean elden = games == ELDEN_RING;
        final boolean elden60 = elden && prefs.getBoolean("elden_patch_60fps", true);
        String resolution = spiderman ? spiderManResolution() : elden ? eldenRingResolution() : "1920x1080";
        if (!standalone) resolution = UpscalePreset.input(upscale, chosenResolution());
        String[] size = resolution.split("x");
        int width = Integer.parseInt(size[0]), height = Integer.parseInt(size[1]);
        boolean below1080 = height < 1080;
        new File(files, "patches").mkdirs();
        new File(files, "user").mkdirs();
        StringBuilder report = new StringBuilder();
        String[] env = new String[games.length];
        boolean spiderMan60Hz = false;
        for (int i = 0; i < games.length; i++) {
            String[] g = games[i];
            String out = g[2].isEmpty() ? d : d + "/" + g[2];
            String preset = null;
            // The preset for the chosen size, made from the recipe and the prepared executable;
            // at 1920x1080 it holds only the writes that apply at every size (empty for U1).
            File boot = new File(out, "boot-linked.bin");
            byte[] made;
            List<String> includedPatches = new ArrayList<>();
            if (spiderman) {
                List<String> skipped = new ArrayList<>();
                try {
                    JSONObject catalog = new JSONObject(readAsset(SPIDER_MAN_PATCHES));
                    made = PatchRecipe.spiderMan(catalog, boot, width, height,
                        id -> prefs.getBoolean("spider_man_patch_" + id, false), skipped, includedPatches);
                } catch (org.json.JSONException | NullPointerException error) {
                    made = null;
                }
                for (String label : skipped) {
                    report.append(AppLanguage.text("Incompatible patch")).append(" · ")
                          .append(AppLanguage.text(label)).append(". ");
                }
                if (made == null) {
                    status(report.append(AppLanguage.text("The selected resolution could not be verified.")).toString());
                    return;
                }
            } else if (elden) {
                java.util.EnumSet<PatchRecipe.EldenEffect> effects =
                    java.util.EnumSet.noneOf(PatchRecipe.EldenEffect.class);
                for (PatchRecipe.EldenEffect effect : PatchRecipe.EldenEffect.values()) {
                    switch (effect) {
                        case DOF: case BLOOM: case SSAO: case DECALS:
                        case ONE_SHADOW_CASCADE: case DYNAMIC_SHADOWS:
                            if (prefs.getBoolean(effect.preference,false)) effects.add(effect);
                            break;
                        default: break;
                    }
                }
                made = EldenGrass.recipe(new File(dir, g[1]), boot, width, height,
                    elden60, effects, grassLimit(), includedPatches);
                if (made == null) {
                    LogExport.start(this);
                    LogExport.note(this, "Elden Ring patch verification failed: " + PatchRecipe.eldenFailure + "\n");
                    status(AppLanguage.text("Incompatible patch") + " · " + PatchRecipe.eldenFailure);
                    return;
                }
            } else {
                made = g[3] == null ? null : makePreset(g[3], boot, width, height);
            }
            if (made == null) {
                if (g[3] != null && below1080)
                    report.append(g[0].toUpperCase(Locale.ROOT)).append(": the resolution recipe does not fit this version of the executable, it runs at 1920x1080 without patches. ");
            } else if (made.length > 24) {
                File p = new File(files, "patches/" + g[0] + "-" + width + "x" + height + ".bin");
                try (FileOutputStream o = new FileOutputStream(p)) {
                    o.write(made);
                    preset = p.getAbsolutePath();
                } catch (IOException e) {
                    report.append(g[0].toUpperCase(Locale.ROOT)).append(": cannot write its patches. ");
                    if (spiderman || elden) {
                        status(report.toString());
                        return;
                    }
                }
            }

            StringBuilder args = new StringBuilder();
            args.append(out).append("/boot-linked.bin\n--content-profile\n").append(out).append("/content.bin\n")
                .append("--app0\n").append(dir).append("\n--user\n").append(d).append("/user\n")
                .append("--timeout\n0\n--log\n").append(new File(files,LogExport.gameLogName(this))).append('\n');
            if (standalone) args.append("--game-profile\n").append(g[0]).append('\n');
            if (preset != null) {
                args.append("--patches\n").append(preset).append('\n');
                if (!includedPatches.isEmpty()) {
                    args.append("--patch-labels\n").append(String.join(", ", includedPatches)).append('\n');
                    spiderMan60Hz = includedPatches.contains("60 FPS");
                }
            }
            writeText(new File(files, "args-" + g[0] + ".txt"), args.toString());
            if (g[0].equals(selected)) writeText(new File(files, "args.txt"), args.toString());
            // The movie decoder's picture size goes with a size below 1080p (port 0015).
            env[i] = !standalone && preset != null && below1080 ? "BB_VDEC_CONTENT=" + width + "x" + height + "\n" : "-BB_VDEC_CONTENT\n";
            if(upscale>0 && made!=null)env[i]+="BB_RENDER_RES="+width+"x"+height+"\nBB_OUTPUT_RES="+UpscalePreset.OUTPUT+"\n";
            else env[i]+="-BB_RENDER_RES\n-BB_OUTPUT_RES\n";
            if(upscale>0 && made==null)env[i]+="BB_UPSCALER=none\n";
            if (elden) {
                env[i] += preset != null && width == 1280 && height == 720
                        ? "BB_ELDEN_PRESENT_720=1\n" : "-BB_ELDEN_PRESENT_720\n";
                boolean profile = prefs.getBoolean("er_timing239",false) ||
                        prefs.getBoolean("er_pair_timings",false);
                env[i] += profile
                        ? "BB_GPU_PROFILE=sample\nBB_IDLE_STATS=1\nBB_FRAME_STATS=1\nBB_SYNC_STATS=1\n"
                        : "-BB_GPU_PROFILE\n-BB_IDLE_STATS\n-BB_FRAME_STATS\n-BB_SYNC_STATS\n";
                env[i] += prefs.getBoolean("er_timing239", false)
                        ? "BB_BUFFER_STATS=1\nBB_TRACKER_LOCK_STATS=1\nBB_ELDEN_TASK_TIMING=1\n"
                        : "-BB_BUFFER_STATS\n-BB_TRACKER_LOCK_STATS\n-BB_ELDEN_TASK_TIMING\n";
                // Revert the aggressive mid-frame submissions from 0.1.33.
                env[i] += "BB_MIDFRAME_FLUSH=0\n-BB_ADAPTIVE_FLUSH\n-BB_ADAPTIVE_FLUSH_MIN\n";
            }
            // U2's aiming autofocus reads a 1x1 render result on the CPU: copied back for U2
            // only, as upstream does (issue #7; it costs elsewhere). More environment overrides.
            if (g[0].equals("u2") && !extraEnv.getText().toString().contains("BB_TINY_READBACK"))
                env[i] += "BB_TINY_READBACK=1\n";
        }
        StringBuilder e = new StringBuilder();
        e.append("BB_MOBILE_UPSCALE=0\n");
        if(upscale>0){iniPut("output_res","1280x720");iniPut("upscaler","fsr3");iniPut("preset",Integer.toString(upscale-1));}
        else {iniPut("preset","0");iniPut("upscaler","off");}
        e.append("# Written by the launcher on every start; edit the settings there.\n");
        e.append("BB_FULLSCREEN=1\nBB_FPS_LOG=").append(eldenRingApp() ? 1 : 0)
                .append("\nBB_THERMAL_LOG=0\nBB_THREAD_NICE=0\n");
        // The game waits when it is two frames ahead of the GPU side (gnmdriver.cpp): a GPU that
        // falls behind (shaders compiling, a slow device) made it trip its own command buffer
        // check (issue #5); no cost on the G2.
        if (!standalone) {
            e.append("BB_MIDFRAME_FLUSH=10\nBB_DEFERRED_SUBMIT=1\nBB_SKIN_BATCH=1\n");
            e.append("BB_CS_SPLIT=256:8f067540\nBB_OBJECT_MOTION=0\nBB_MAX_FRAMES_AHEAD=2\n");
        }
        e.append("BB_DUMP_REQUEST=").append(d).append("/dump-request\n");
        String cpus = fastCpus();
        if (cpus != null) e.append("BB_RENDER_CPUS=").append(cpus).append('\n');
        File lossless = new File(files, "Lossless.dll");
        if (!elden && lossless.isFile()) e.append("BB_LSFG_DLL=").append(lossless.getAbsolutePath()).append('\n');
        if (elden) {
            iniPut("frame_gen", "off");
            iniPut("lsfg_dll", "");
            try {
                String selection = driver();
                File pkg;
                if (selection.startsWith("pkg:custom_") && selection.substring(4).matches("[A-Za-z0-9_.-]+")) {
                    pkg = new File(driversDir(),selection.substring(4));
                } else {
                    String bundled = ER16;
                    String version = "ER16-profile";
                    pkg = new File(driversDir(),bundled);
                    JSONObject meta = packageMeta(pkg);
                    if (meta == null || !version.equals(meta.optString("packageVersion")) ||
                            !"libvulkan_freedreno.so".equals(packageLibrary(pkg))) {
                        try (InputStream in = getAssets().open("drivers/" + bundled + ".zip")) {
                            if (!bundled.equals(unpackDriver(in,bundled,true))) throw new IOException(bundled);
                        }
                    }
                }
                String lib = checkedTurnip(pkg);
                e.append("BB_VK_DRIVER=").append(lib).append("\nBB_VK_DRIVER_DIR=").append(pkg.getAbsolutePath()).append('\n');
            } catch (IOException ex) {
                status(er("Select TURNIP ELDEN RING or reinstall the driver. ","Selecione TURNIP ELDEN RING ou reinstale o driver. ")+ex.getMessage());
                return;
            }
        } else {
            String driver = driver();
            if (driver.equals("auto")) driver = automaticDriver();
            if (driver.equals("turnip")) e.append("BB_VK_DRIVER=libvulkan_freedreno.so\n");
            else if (driver.startsWith("pkg:")) {
                File pkg = new File(driversDir(), driver.substring(4));
                String lib = packageLibrary(pkg);
                if (lib != null) e.append("BB_VK_DRIVER=").append(lib).append("\nBB_VK_DRIVER_DIR=").append(pkg.getAbsolutePath()).append('\n');
                else report.append("The chosen driver package is missing or broken: the system driver is used. ");
            }
        }
        if (!elden && uncapped.isChecked()) e.append("BB_VBLANK_HZ=0\n");
        if (spiderMan60Hz && spiderman) e.append("BB_SPIDERMAN_FRAME_PACING=1\n");
        if (elden) {
            e.append(prefs.getBoolean("er_pair_timings",false)?"BB_ELDEN_AB216=1\n":"BB_ELDEN_AB216=0\n");
            e.append("BB_ELDEN_PREP214=1\nBB_ELDEN_SDR214=1\nBB_ELDEN_COMMAND_CLUSTER=1\n");
            // Fixed settings ignore stale preferences from 0.2.10.
            e.append("BB_ELDEN_FAST_SETS=1\nBB_ELDEN_RESIDENT210=1\nBB_ELDEN_MATERIAL_POOL=1\n");
            e.append("BB_ELDEN_SECOND_CLOSED_FEED=0\nBB_ELDEN_FEED_STORED=0\nBB_ELDEN_HUD210=1\n");
            e.append("BB_ELDEN_GEOMETRY211=0\n");
            e.append("BB_ELDEN_GPU211=0\n");
            e.append("BB_ELDEN_VRS=0\nBB_ELDEN_VRS_CUTOUT=0\n");
            e.append("BB_ELDEN_GRAPHICS_BIND_AB=1\nBB_ELDEN_DEPTH_TEST_DRAW_AB=0\n");
            e.append("BB_ELDEN_DRAW_WORK_PROFILE=0\n");
            e.append("BB_ELDEN_DRAW_CLUSTER=1\n");
        }
        e.append("BB_SHOW_FPS=").append(showFps.isChecked()?1:0).append('\n');
        if (!elden && extraEnv != null) e.append(extraEnv.getText().toString().trim()).append('\n');
        writeText(new File(files, "env.txt"), e.toString());
        for (int i = 0; i < games.length; i++) writeText(new File(files, "env-" + games[i][0] + ".txt"), env[i]);
        new File(files, "loadexec.txt").delete();
        if (elden) iniPut("fps_limit", "60");
        RadioButton limit = fpsLimit == null ? null : fpsLimit.findViewById(fpsLimit.getCheckedRadioButtonId());
        if (limit != null) {
            String fps = (String) limit.getTag();
            // An active 60 FPS guest patch and the older 30 FPS host preset conflict.
            iniPut("fps_limit", spiderMan60Hz && fps.equals("30") ? "60" : fps);
        }
        RadioButton pad = touchPad.findViewById(touchPad.getCheckedRadioButtonId());
        if (pad != null) iniPut("touch_pad", (String) pad.getTag());
        if (report.length() > 0) status(report.toString());
        Intent i = new Intent(this, GameActivity.class);
        if (!eldenRingApp()) i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        startActivity(i);
        finish();
    }

    // ---- Vulkan drivers ----

    /** Installed driver packages live in the app's private storage: Android loads libraries from
     *  there, not from shared storage. One folder per package: meta.json and the library. */
    private File driversDir() {
        File d = new File(getFilesDir(), "drivers");
        d.mkdirs();
        return d;
    }

    /** "turnip" (the bundled Turnip), "system", or "pkg:<folder>" (an installed package). */
    private String driver() {
        String d = prefs.getString("driver", null);
        if (d == null) d = prefs.contains("turnip") ? (prefs.getBoolean("turnip", false) ? "turnip" : "system") : "auto";
        return d;
    }

    private String automaticDriver() {
        if (standaloneApp() && !hasBundledTurnip()) return "system";
        if ((gpuChip >>> 24) == 0x44) {
            try {
                String asset = "Turnip_Gen8_V37";
                File marker = new File(driversDir(), ".gen8-v37");
                String installed = marker.isFile() ? readText(marker).trim() : "";
                if (!installed.isEmpty() && packageLibrary(new File(driversDir(), installed)) != null) return "pkg:" + installed;
                try (InputStream in = getAssets().open("drivers/" + asset + ".zip")) {
                    installed = installDriver(in, asset);
                }
                writeText(marker, installed);
                return "pkg:" + installed;
            } catch (Exception ex) {
                status("Automatic Gen8 driver failed: " + ex.getMessage() + ". Using bundled Turnip.");
                return "turnip";
            }
        }
        return new File("/dev/kgsl-3d0").exists() ? "turnip" : "system";
    }

    private boolean hasBundledTurnip() {
        return new File(getApplicationInfo().nativeLibraryDir, "libvulkan_freedreno.so").isFile();
    }

    private static JSONObject packageMeta(File dir) {
        try {
            String text = readText(new File(dir, "meta.json"));
            return text.isEmpty() ? null : new JSONObject(text);
        } catch (Exception e) {
            return null;
        }
    }

    /** The package's library (meta.json libraryName) when the file is there, else null. */
    private static String packageLibrary(File dir) {
        JSONObject meta = packageMeta(dir);
        String lib = meta != null ? meta.optString("libraryName", "") : "";
        return !lib.isEmpty() && new File(dir, lib).isFile() ? lib : null;
    }

    private void buildDriverList() {
        driverList.removeAllViews();
        drivers = new RadioGroup(this);
        boolean kgsl = new File("/dev/kgsl-3d0").exists();
        boolean turnip = !standaloneApp() || hasBundledTurnip();
        List<String[]> options = new ArrayList<>();
        String automatic = AppLanguage.text("System Vulkan driver");
        if (turnip && (gpuChip >>> 24) == 0x44)
            automatic = "Turnip Gen8 V37 (Adreno 8xx)";
        else if (turnip && kgsl) automatic = AppLanguage.text("Bundled Turnip") + " (Adreno)";
        if (eldenRingApp()) {
            options.add(new String[]{"er16","TURNIP ELDEN RING"});
        } else {
        options.add(new String[] {"auto", AppLanguage.text("Automatic") + ": " + automatic});
        if (turnip) options.add(new String[] {"turnip", AppLanguage.text("Bundled Turnip")+" · Mesa 26.2.5 · Adreno"+(kgsl?"":" · "+AppLanguage.text("Adreno GPU not detected"))});
        options.add(new String[] {"system", AppLanguage.text("System Vulkan driver")+(kgsl?" · "+AppLanguage.text("Untested with these games"):"")});
        }
        File[] installed = driversDir().listFiles(File::isDirectory);
        if (installed != null) {
            java.util.Arrays.sort(installed);
            for (File d : installed) {
                if (eldenRingApp() && !d.getName().startsWith("custom_")) continue;
                JSONObject meta = packageMeta(d);
                String label = meta != null ? meta.optString("name", d.getName()) : d.getName();
                String version = meta != null ? meta.optString("driverVersion", "") : "";
                String author = meta != null ? meta.optString("author", "") : "";
                String detail = version.isEmpty() ? author : author.isEmpty() ? version : version + ", " + author;
                if (!detail.isEmpty()) label += " (" + detail + ")";
                if (packageLibrary(d) == null) label += " · "+AppLanguage.text("Driver library is missing");
                options.add(new String[] {"pkg:" + d.getName(), label});
            }
        }
        drivers.setOnCheckedChangeListener((g, id) -> {
            RadioButton b = g.findViewById(id);
            if (b != null) prefs.edit().putString("driver", (String) b.getTag()).apply();
        });
        String current = prefs.getString("driver", eldenRingApp() ? "er16" : "auto");
        for (String[] o : options) {
            RadioButton b = new RadioButton(this);
            b.setText(AppLanguage.text(o[1]));
            b.setId(View.generateViewId());
            b.setTag(o[0]);
            drivers.addView(b);
            if (o[0].equals(current)) drivers.check(b.getId());
        }
        // The chosen package is gone: back to the default.
        if (drivers.getCheckedRadioButtonId() == -1) drivers.check(drivers.getChildAt(0).getId());
        driverList.addView(drivers);
        styleChildren(driverList);
    }

    /** Unpacks a driver package (a zip with meta.json and the driver library) into
     *  driversDir()/<name>; the folder's name. */
    private String installDriver(InputStream in, String fallbackName) throws IOException {
        return unpackDriver(in,fallbackName,false);
    }

    private static final String ER16="Turnip_V41_Elden_Ring_ER16_Profile_G8";
    private static String checkedTurnip(File dir) throws IOException {
        JSONObject meta=packageMeta(dir);
        if (meta==null || meta.optInt("minApi",0)>android.os.Build.VERSION.SDK_INT)
            throw new IOException("Incompatible driver metadata");
        String lib=meta.optString("libraryName","");
        EldenDriver.validate(dir,lib);
        return lib;
    }

    private synchronized String unpackDriver(InputStream in,String fallbackName,boolean bundled) throws IOException {
        File tmp = new File(driversDir(), ".new-" + System.nanoTime());
        if (!tmp.mkdirs()) throw new IOException("cannot create " + tmp);
        try {
            long total = 0;
            try (ZipInputStream zip = new ZipInputStream(new java.io.BufferedInputStream(in))) {
                for (ZipEntry e; (e = zip.getNextEntry()) != null;) {
                    if (e.isDirectory()) continue;
                    String name = new File(e.getName()).getName(); // a package is one flat folder
                    if (name.isEmpty() || name.startsWith(".")) continue;
                    if (eldenRingApp() && new File(tmp,name).exists()) throw new IOException("Duplicate driver entry");
                    try (OutputStream out = new FileOutputStream(new File(tmp, name))) {
                        byte[] buf = new byte[1 << 16];
                        for (int n; (n = zip.read(buf)) > 0;) {
                            out.write(buf, 0, n);
                            if ((total += n) > (256L << 20)) throw new IOException("the package is over 256 MB");
                        }
                    }
                }
            }
            JSONObject meta = packageMeta(tmp);
            if (meta == null) throw new IOException("no meta.json in the package (not a driver package?)");
            if (eldenRingApp()) checkedTurnip(tmp);
            if (packageLibrary(tmp) == null) throw new IOException("the library named in meta.json is not in the package");
            String name = meta.optString("name", fallbackName).replaceAll("[^A-Za-z0-9._-]+", "_");
            if (name.isEmpty() || name.startsWith(".")) name = "driver";
            if (name.length() > 60) name = name.substring(0, 60);
            if (eldenRingApp()) {
                if (bundled && !name.equals(fallbackName)) throw new IOException("Unexpected bundled driver");
                if (!bundled) {
                    String base="custom_"+name;
                    name=base;
                    for(int n=2;new File(driversDir(),name).exists();n++) name=base+"_"+n;
                }
            }
            File dir = new File(driversDir(), name);
            if (dir.exists()) deleteTree(dir);
            if (!tmp.renameTo(dir)) throw new IOException("cannot rename to " + dir);
            return name;
        } finally {
            if (tmp.exists()) deleteTree(tmp);
        }
    }

    /** The zip assets of the sources' latest releases, picked from a list, then fetchDriver. */
    private void downloadDriver() {
        status("Looking up the driver releases ...");
        new Thread(() -> {
            List<String[]> found = new ArrayList<>(); // {label, url, file name}
            StringBuilder errors = new StringBuilder();
            for (String repo : DRIVER_SOURCES) {
                try {
                    JSONArray releases = new JSONArray(fetch("https://api.github.com/repos/" + repo + "/releases?per_page=6"));
                    for (int i = 0; i < releases.length(); i++) {
                        JSONObject r = releases.getJSONObject(i);
                        JSONArray assets = r.getJSONArray("assets");
                        for (int j = 0; j < assets.length(); j++) {
                            JSONObject a = assets.getJSONObject(j);
                            String name = a.getString("name");
                            long size = a.getLong("size");
                            if (!name.toLowerCase(Locale.ROOT).endsWith(".zip") || size > (256L << 20)) continue;
                            found.add(new String[] {repo.substring(0, repo.indexOf('/')) + ": " + name + "  ("
                                                    + r.optString("published_at", "").replaceAll("T.*", "") + ", "
                                                    + Math.max(1, size >> 20) + " MB)",
                                                    a.getString("browser_download_url"), name});
                        }
                    }
                } catch (Exception e) {
                    errors.append(repo).append(": ").append(e.getMessage()).append(". ");
                }
            }
            runOnUiThread(() -> {
                if (found.isEmpty()) {
                    status("No packages found. " + errors);
                    return;
                }
                status(errors.toString());
                CharSequence[] items = new CharSequence[found.size()];
                for (int i = 0; i < items.length; i++) items[i] = found.get(i)[0];
                new ExpeditionDialog(this).setTitle(AppLanguage.text("Download a driver package"))
                    .setItems(items, (d, which) -> fetchDriver(found.get(which)[1], found.get(which)[2]))
                    .setNegativeButton("Cancel", null).show();
            });
        }).start();
    }

    private void fetchDriver(String url, String fileName) {
        status("Downloading " + fileName + " ...");
        new Thread(() -> {
            try (InputStream in = open(url).getInputStream()) {
                String name = installDriver(in, fileName.replaceAll("(?i)\\.zip$", ""));
                prefs.edit().putString("driver", "pkg:" + name).apply();
                runOnUiThread(this::buildDriverList);
                status("Driver package installed and selected: " + name);
            } catch (Exception e) {
                status("Downloading failed: " + e.getMessage());
            }
        }).start();
    }

    private void removeDriver() {
        String d = driver();
        if (!d.startsWith("pkg:")) {
            status("Select an installed package to remove it.");
            return;
        }
        File dir = new File(driversDir(), d.substring(4));
        new ExpeditionDialog(this).setTitle(AppLanguage.text("Remove the driver package"))
            .setMessage(AppLanguage.text("Remove " + dir.getName() + "?"))
            .setPositiveButton("Remove", (dl, w) -> {
                deleteTree(dir);
                prefs.edit().putString("driver", eldenRingApp() ? "er16" : standaloneApp() ? "auto" :
                    new File("/dev/kgsl-3d0").exists() ? "turnip" : "system").apply();
                buildDriverList();
                status("Removed " + dir.getName());
            })
            .setNegativeButton("Cancel", null).show();
    }

    private HttpURLConnection open(String url) throws IOException {
        HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
        c.setConnectTimeout(15000);
        c.setReadTimeout(60000);
        String userAgent = eldenRingApp() ? "elden-ring-android" : spiderManApp() ? "spider-man-android" : "uncharted-android";
        c.setRequestProperty("User-Agent", userAgent);
        c.setRequestProperty("Accept", "application/vnd.github+json, */*");
        if (c.getResponseCode() != 200) throw new IOException("HTTP " + c.getResponseCode() + " from " + new URL(url).getHost());
        return c;
    }

    private String fetch(String url) throws IOException {
        try (InputStream in = open(url).getInputStream()) {
            return new String(in.readAllBytes(), "UTF-8");
        }
    }

    private void savePicker(boolean export){
        if(busy)return;
        Intent intent=new Intent(export?Intent.ACTION_CREATE_DOCUMENT:Intent.ACTION_OPEN_DOCUMENT)
                .setType(export?"application/zip":"*/*").addCategory(Intent.CATEGORY_OPENABLE);
        if(export)intent.putExtra(Intent.EXTRA_TITLE,"Elden-Ring-"+System.currentTimeMillis()+".zip");
        startActivityForResult(intent,export?81:82);
    }

    private void transferSaves(Uri uri,boolean export){
        if(busy)return;
        busy=true;refresh();status(er("Processing saves…","Processando saves…"));
        new Thread(()->{
            File user=new File(files,"user");
            String result;
            try{
                if(export){
                    try(java.io.OutputStream out=getContentResolver().openOutputStream(uri,"wt")){
                        if(out==null)throw new IOException("ZIP");
                        EldenFiles.export(user,out);
                    }
                    result=er("Saves exported","Saves exportados");
                }else{
                    File backup=new File(files,"before-import-"+System.currentTimeMillis());
                    java.nio.file.Files.createDirectories(backup.getParentFile().toPath());
                    try(java.io.InputStream in=getContentResolver().openInputStream(uri)){
                        if(in==null)throw new IOException("ZIP");
                        EldenFiles.restore(user,in,backup);
                    }
                    result=er("Saves imported. Backup in ","Saves importados. Backup em ")+backup;
                }
            }catch(Exception e){result=er("Save transfer failed. ","Falha ao transferir saves. ")+e.getMessage();}
            final String message=result;
            runOnUiThread(()->{busy=false;refresh();status(message);});
        },"elden-saves").start();
    }

    // ---- saves ----

    /** Where save backups go: shared storage survives the app (all files access). */
    private File backups() {
        return new File(Environment.getExternalStorageDirectory(),
            eldenRingApp() ? "Documents/elden-ring-daedalus" :
            spiderManApp() ? "Documents/spider-man-daedalus" : "Documents/uncharted-android");
    }

    /** files/user (the PS4 user profile: saves, settings) copied to backups()/saves-<time>; the
     *  backup's path, or null. */
    private String backupSaves() {
        File user = new File(files, "user");
        if (!user.isDirectory()) return null;
        String stamp = new java.text.SimpleDateFormat("yyyyMMdd-HHmmss", Locale.ROOT).format(new java.util.Date());
        File to = new File(backups(), "saves-" + stamp);
        try {
            copyTree(user, to);
            return to.getAbsolutePath();
        } catch (IOException e) {
            return null;
        }
    }

    /** The newest backup back into files/user, after backing up the current saves. */
    private void restoreSaves() {
        if(busy)return;
        File[] list = backups().listFiles(f -> f.isDirectory() && f.getName().startsWith("saves-"));
        if (list == null || list.length == 0) {
            status("No backups in " + backups());
            return;
        }
        java.util.Arrays.sort(list);
        File newest = list[list.length - 1];
        new ExpeditionDialog(this).setTitle(AppLanguage.text("Restore saves"))
            .setMessage(AppLanguage.text("Replace the app's saves with " + newest.getName() + "? The current ones are backed up first."))
            .setPositiveButton("Restore", (d, w) -> {
                File user = new File(files, "user");
                if (user.isDirectory() && backupSaves() == null) {
                    status("Backing up the current saves failed: nothing was changed.");
                    return;
                }
                try {
                    deleteTree(user);
                    copyTree(newest, user);
                    status("Saves restored from " + newest.getName());
                } catch (IOException e) {
                    status("Restoring failed: " + e.getMessage());
                }
            })
            .setNegativeButton("Cancel", null).show();
    }

    private static void copyTree(File from, File to) throws IOException {
        if (from.isDirectory()) {
            if (!to.isDirectory() && !to.mkdirs()) throw new IOException("cannot create " + to);
            String[] names = from.list();
            if (names != null)
                for (String n : names) copyTree(new File(from, n), new File(to, n));
        } else {
            try (InputStream in = new java.io.FileInputStream(from); OutputStream out = new FileOutputStream(to)) {
                byte[] buf = new byte[1 << 16];
                for (int n; (n = in.read(buf)) > 0;) out.write(buf, 0, n);
            }
        }
    }

    private static void deleteTree(File f) {
        File[] children = f.listFiles();
        if (children != null)
            for (File c : children) deleteTree(c);
        f.delete();
    }

    /** The licenses of everything in the app (assets/licenses.txt, game_app/licenses.sh). */
    private void showLicenses() {
        String text = readAsset("licenses.txt");
        ScrollView scroll = new ScrollView(this);
        TextView t = new TextView(this);
        t.setText(AppLanguage.text(text.isEmpty() ? "This build has no license file (build.sh PUBLIC=1 with licenses.sh's output)." : text));
        t.setTextSize(12);
        t.setTypeface(Typeface.MONOSPACE);
        t.setPadding(dp(16), dp(16), dp(16), dp(16));
        t.setTextIsSelectable(true);
        scroll.addView(t);
        new ExpeditionDialog(this).setTitle(AppLanguage.text("Licenses")).setView(scroll)
            .setPositiveButton("Close", null).show();
    }

    // ---- files ----

    private static String readText(File f) {
        try (InputStream in = new java.io.FileInputStream(f)) {
            return new String(in.readAllBytes(), "UTF-8");
        } catch (IOException e) {
            return "";
        }
    }

    private static void writeText(File f, String s) {
        try (FileWriter w = new FileWriter(f)) {
            w.write(s);
        } catch (IOException e) {
            throw new java.io.UncheckedIOException("Could not write " + f.getName(), e);
        }
    }

    private byte[] readAssetBytes(String name) {
        try (InputStream in = getAssets().open(name)) {
            return in.readAllBytes();
        } catch (IOException e) {
            return null;
        }
    }

    private String readAsset(String name) {
        byte[] b = readAssetBytes(name);
        try {
            return b != null ? new String(b, "UTF-8") : "";
        } catch (IOException e) {
            return "";
        }
    }

    private boolean copyAsset(String name, File to) {
        byte[] b = readAssetBytes(name);
        if (b == null) return false;
        try (OutputStream out = new FileOutputStream(to)) {
            out.write(b);
            return true;
        } catch (IOException e) {
            return false;
        }
    }
}
