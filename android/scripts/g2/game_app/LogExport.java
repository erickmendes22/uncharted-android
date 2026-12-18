package dev.unchartedg2.game;
import android.app.Activity;
import android.content.Intent;
import android.widget.Toast;
import java.io.*;
import java.text.SimpleDateFormat;
import java.util.*;
final class LogExport {
 private static final int REQUEST_LOG=5100, REQUEST_CAPTURE=5101;
 static String gameLogName(Activity a){return appName(a).toLowerCase(Locale.ROOT)+".log";}
 private static String appName(Activity a){
  switch (a.getPackageName()) {
   case "com.daedalus.spiderman": return "Spider-Man-Daedalus";
   case "com.daedalus.eldenring": return "Elden-Ring-Daedalus";
   default: return "Uncharted-Daedalus";
  }
 }
 private static File logDirectory(Activity activity) {
  File external = activity.getExternalFilesDir(null);
  return external != null ? external : activity.getFilesDir();
 }
 static File source(Activity a){File root=logDirectory(a);File f=new File(root,gameLogName(a));if(f.isFile())return f;f=new File(root,"uncharted-daedalus.log");if(f.isFile())return f;f=new File(root,"uncharted.log");return f.isFile()?f:new File(root,"bb-probe.log");}
 static void start(Activity activity) {
  String installed = "";
  try {
   android.content.pm.PackageInfo info = activity.getPackageManager()
       .getPackageInfo(activity.getPackageName(), 0);
   installed = "Installed build: " + info.versionName + " (" + info.getLongVersionCode()
       + "), package " + activity.getPackageName() + "\n";
  } catch (android.content.pm.PackageManager.NameNotFoundException unavailable) {
   installed = "Installed build: unavailable\n";
  }
  writeStartup(activity, appName(activity) + " startup (Android API " +
      android.os.Build.VERSION.SDK_INT + ")\n" + installed, false);
 }
 static void startupFailure(Activity activity, String stage, Throwable error) {
  android.util.Log.e("DaedalusStartup", stage, error);
  StringWriter details = new StringWriter();
  details.append(stage).append('\n');
  error.printStackTrace(new PrintWriter(details));
  writeStartup(activity, details.toString(), true);
 }
 static void note(Activity activity, String message) { writeStartup(activity, message, true); }
 private static void writeStartup(Activity activity, String message, boolean append) {
  File log = new File(logDirectory(activity), gameLogName(activity));
  try (FileOutputStream out = new FileOutputStream(log, append)) {
   out.write(message.getBytes(java.nio.charset.StandardCharsets.UTF_8));
  } catch (IOException | SecurityException error) {
   android.util.Log.w("DaedalusStartup", "Could not write the game log", error);
  }
 }
 static void pick(Activity a) {
  if (!source(a).isFile()) {
   Toast.makeText(a, AppLanguage.text("No game log yet."), Toast.LENGTH_LONG).show();
   return;
  }
  String timestamp = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.ROOT).format(new Date());
  pickDocument(a, appName(a) + "-" + timestamp + ".log", REQUEST_LOG);
 }
 static void pickCapture(Activity a) {
  File capture = latestCapture(a);
  if (capture == null) {
   Toast.makeText(a, AppLanguage.text("No GPU capture yet."), Toast.LENGTH_LONG).show();
   return;
  }
  pickDocument(a, capture.getName(), REQUEST_CAPTURE);
 }
 private static File latestCapture(Activity a) {
  File[] captures = new File(logDirectory(a), "captures").listFiles(
      (dir, name) -> name.startsWith("frame_") && name.endsWith(".txt"));
  return captures == null ? null : Arrays.stream(captures)
      .filter(File::isFile).max(Comparator.comparingLong(File::lastModified)).orElse(null);
 }
 private static void pickDocument(Activity a, String filename, int request) {
  a.startActivityForResult(new Intent(Intent.ACTION_CREATE_DOCUMENT)
      .addCategory(Intent.CATEGORY_OPENABLE).setType("text/plain")
      .putExtra(Intent.EXTRA_TITLE, filename), request);
 }
 // Read Android's own exit classification only when exporting, with no per-frame work.
 // This is explicitly the previous process, not a diagnosis of the running session.
 static String exitReason(int reason){
  switch(reason){
   case android.app.ApplicationExitInfo.REASON_CRASH_NATIVE:return "native_crash";
   case android.app.ApplicationExitInfo.REASON_CRASH:return "java_crash";
   case android.app.ApplicationExitInfo.REASON_LOW_MEMORY:return "low_memory";
   case android.app.ApplicationExitInfo.REASON_ANR:return "anr";
   case android.app.ApplicationExitInfo.REASON_SIGNALED:return "signal";
   case android.app.ApplicationExitInfo.REASON_EXCESSIVE_RESOURCE_USAGE:return "resource_limit";
   case android.app.ApplicationExitInfo.REASON_USER_REQUESTED:return "user_requested";
   case android.app.ApplicationExitInfo.REASON_USER_STOPPED:return "user_stopped";
   case android.app.ApplicationExitInfo.REASON_EXIT_SELF:return "self_exit";
   default:return "other";
  }
 }
 static String previousExit(Activity a){
  try{
   android.app.ActivityManager am=a.getSystemService(android.app.ActivityManager.class);
   if(am==null)return "";
   java.util.List<android.app.ApplicationExitInfo> exits=am.getHistoricalProcessExitReasons(a.getPackageName(),0,5);
   for(android.app.ApplicationExitInfo exit:exits){
    String name=exit.getProcessName();if(name!=null && name.endsWith(":restart"))continue;
    return "Previous process exit (Android): time="+new java.text.SimpleDateFormat("yyyy-MM-dd HH:mm:ss Z",Locale.ROOT).format(new Date(exit.getTimestamp()))
     +" reason="+exitReason(exit.getReason())+"("+exit.getReason()+") status="+exit.getStatus()+" rss_kib="+exit.getRss()+" pss_kib="+exit.getPss()
     +" description="+exit.getDescription()+"\n--- Current session log ---\n";
   }
  }catch(RuntimeException unavailable){}
  return "";
 }
 static boolean result(Activity a, int request, int result, Intent intent) {
  if (request != REQUEST_LOG && request != REQUEST_CAPTURE) return false;
  if (result != Activity.RESULT_OK || intent == null || intent.getData() == null) return true;
  android.net.Uri uri = intent.getData();
  boolean capture = request == REQUEST_CAPTURE;
  new Thread(() -> {
   String message;
   try {
    File file = capture ? latestCapture(a) : source(a);
    if (file == null) throw new IOException(AppLanguage.text("No GPU capture yet."));
    try (InputStream in = new FileInputStream(file);
         OutputStream out = a.getContentResolver().openOutputStream(uri, "wt")) {
     if (out == null) throw new IOException("Cannot open destination");
     if (!capture) out.write(previousExit(a).getBytes(java.nio.charset.StandardCharsets.UTF_8));
     byte[] buffer = new byte[65536];
     for (int n; (n = in.read(buffer)) != -1;) out.write(buffer, 0, n);
     if (!capture && "com.daedalus.eldenring".equals(a.getPackageName())) out.write(EldenCpuMonitor.history().getBytes(java.nio.charset.StandardCharsets.UTF_8));
    }
    message = AppLanguage.text(capture ? "GPU capture exported." : "Log exported successfully.");
   } catch (Exception e) {
    message = AppLanguage.text(capture ? "GPU capture export failed" : "Log export failed")
        + ": " + e.getMessage();
   }
   final String text = message;
   a.runOnUiThread(() -> Toast.makeText(a, text, Toast.LENGTH_LONG).show());
  }, "daedalus-log-export").start();
  return true;
 }
}

/** Process time includes every app thread, but not a separate compiler process. */
final class EldenCpuMonitor {
 private static final ArrayDeque<String> recent=new ArrayDeque<>();
 private static String launcher="";
 private volatile Thread worker;
 static synchronized String launcherSummary(){return launcher;}
 static synchronized String history(){return "\n"+String.join("\n",recent)+"\n";}
 private static synchronized void record(boolean home,String line){
  if(home)launcher=line+"\n";
  else {
   if(recent.size()==60)recent.removeFirst();
   recent.addLast(line);
  }
 }
 void stop(){
  Thread t=worker;
  worker=null;
  if(t!=null)t.interrupt();
 }
 void start(Activity activity,String phase,java.util.function.Consumer<String> display){
  stop();
  Thread t=new Thread(()->{
   try {
    android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_BACKGROUND);
    long hz=android.system.Os.sysconf(android.system.OsConstants._SC_CLK_TCK);
    Map<String,Long> prev=new HashMap<>();
    sample(prev,new HashMap<>(),0,hz);
    long last=android.os.SystemClock.elapsedRealtime(),cpu=android.os.Process.getElapsedCpuTime();
    Thread self=Thread.currentThread();
    while(worker==self){
     Thread.sleep(5000);
     long now=android.os.SystemClock.elapsedRealtime(),used=android.os.Process.getElapsedCpuTime();
     long dt=Math.max(1,now-last);
     Map<String,Long> next=new HashMap<>();
     String top=sample(next,prev,dt,hz);
     if(worker!=self)return;
     double cores=(used-cpu)/(double)dt;
     String value=String.format(Locale.ROOT,"%s · %.2f núcleos em uso",phase,cores);
     record(display!=null,String.format(Locale.ROOT,"App CPU %s elapsed=%dms window=%dms cores=%.3f top (100%%=1 core, last CPU): %s",phase,now,dt,cores,top)+(display==null?conditions(activity):""));
     if(display!=null)activity.runOnUiThread(()->{if(worker==self)display.accept(value+(top.isEmpty()||top.equals("unavailable")?"":" · "+top.split(", ",2)[0]));});
     last=now;cpu=used;prev=next;
    }
   }catch(InterruptedException stopped){Thread.currentThread().interrupt();}
    catch(RuntimeException unavailable){android.util.Log.w("EldenCPU","CPU sample unavailable",unavailable);}
  },"EldenCpuSample");
  worker=t;
  t.start();
 }
 private static String freq(String path) {
  try(BufferedReader in=new BufferedReader(new FileReader(path),64)){
   long value=Long.parseLong(in.readLine().trim());
   if(value>0)return Long.toString(value);
  }catch(Exception unavailable){}
  return "na";
 }
 private static String conditions(Activity activity) {
  int thermal=-1;
  if(android.os.Build.VERSION.SDK_INT>=29)try{
   thermal=activity.getSystemService(android.os.PowerManager.class).getCurrentThermalStatus();
  }catch(RuntimeException ignored){}
  String cpu="na";
  for(int i=Runtime.getRuntime().availableProcessors()-1;i>=0;i--){
   String f=freq("/sys/devices/system/cpu/cpu"+i+"/cpufreq/scaling_cur_freq");
   if(!"na".equals(f)){cpu=i+"@"+f;break;}
  }
  return " thermalStatus="+thermal+" cpuAtKHz="+cpu+" gpuHz="+freq("/sys/class/kgsl/kgsl-3d0/gpuclk");
 }
 static String sample(Map<String,Long> next,Map<String,Long> prev,long ms,long hz){
  File[] tasks=new File("/proc/self/task").listFiles();
  if(tasks==null||hz<=0)return "unavailable";
  TreeMap<Long,List<String>> hot=new TreeMap<>(Collections.reverseOrder());
  long prep=0,scan=0,recorder=0,guestJobs=0,unlisted=0;
  for(File task:tasks){
   if(Thread.currentThread().isInterrupted())break;
   try(BufferedReader r=new BufferedReader(new FileReader(new File(task,"stat")),1024)){
    String s=r.readLine();
    if(s==null)continue;
    int end=s.lastIndexOf(')');
    String[] f=s.substring(end+2).split(" ",38);
    String key=task.getName()+"/"+f[19];
    long ticks=Long.parseLong(f[11])+Long.parseLong(f[12]);
    next.put(key,ticks);
    Long old=prev.get(key);
    if(old==null||ticks<=old||ms<=0)continue;
    String name=s.substring(s.indexOf('(')+1,end);
    long delta=ticks-old;
    if(name.startsWith("bb:DrawPrep"))prep+=delta;
    if(name.equals("bb:DrawScan"))scan+=delta;
    if(name.equals("bb:VkRecorder"))recorder+=delta;
    if(name.startsWith("FD4JobWorker")||name.startsWith("HavokWorker")||name.startsWith("EzWorkPool"))guestJobs+=delta;
    unlisted+=delta;
    hot.computeIfAbsent(delta,k->new ArrayList<>()).add(name+"#"+task.getName()+"@"+f[36]);
   }catch(IOException|RuntimeException gone){ /* A thread may exit between list and read. */ }
  }
  ArrayList<String> out=new ArrayList<>();
  outer:for(Map.Entry<Long,List<String>> entry:hot.entrySet())for(String name:entry.getValue()){
   out.add(String.format(Locale.ROOT,"%s %.1f%%",name,entry.getKey()*100000.0/hz/ms));
   unlisted-=entry.getKey();
   if(out.size()==8)break outer;
  }
  if(next.isEmpty()||ms<=0)return "unavailable";
  double scale=100000.0/hz/ms;
  return String.join(", ",out)+String.format(Locale.ROOT,
    " otherThreads=%.1f%% groups(included) prep=%.1f%% scan=%.1f%% recorder=%.1f%% guestJobs=%.1f%%",
    scale*unlisted,scale*prep,scale*scan,scale*recorder,scale*guestJobs);
 }
}
