#!/usr/bin/env python3
# SDL's Java side hands a pen on to the program as if it were a finger. Mangaka needs to tell the two apart (the pen
# draws, fingers move the page), so SDLSurface.java gets a few lines that pass the pen on by itself: where it is, how
# hard it presses, and where it hovers. Usage: pen.py path/to/SDLSurface.java
import sys

path = sys.argv[1]
s = open(path).read()

touch = '''    public boolean onTouch(View v, MotionEvent event) {
'''
pen = touch + '''        int penTool = event.getToolType(0);
        if (penTool == MotionEvent.TOOL_TYPE_STYLUS || penTool == MotionEvent.TOOL_TYPE_ERASER) {
            int a = event.getActionMasked();
            if (a == MotionEvent.ACTION_DOWN || a == MotionEvent.ACTION_MOVE) {
                for (int h = 0; h < event.getHistorySize(); h++) {
                    nativePen(a == MotionEvent.ACTION_DOWN && h == 0 ? 0 : 2, event.getHistoricalX(0, h),
                              event.getHistoricalY(0, h), event.getHistoricalPressure(0, h));
                }
                nativePen(a == MotionEvent.ACTION_DOWN && event.getHistorySize() == 0 ? 0 : 2, event.getX(0), event.getY(0),
                          event.getPressure(0));
            } else if (a == MotionEvent.ACTION_UP || a == MotionEvent.ACTION_CANCEL) {
                nativePen(1, event.getX(0), event.getY(0), 0);
            }
            return true;
        }
'''
hover = '''    public static native void nativePen(int what, float x, float y, float p);

    @Override
    public boolean onHoverEvent(MotionEvent event) {
        int penTool = event.getToolType(0);
        if (penTool == MotionEvent.TOOL_TYPE_STYLUS || penTool == MotionEvent.TOOL_TYPE_ERASER) {
            nativePen(event.getActionMasked() == MotionEvent.ACTION_HOVER_EXIT ? 4 : 3, event.getX(0), event.getY(0), 0);
            return true;
        }
        return super.onHoverEvent(event);
    }

    // Touch events
    @Override
'''
if s.count(touch) != 1 or s.count('    // Touch events\n    @Override\n') != 1:
    sys.exit('SDLSurface.java is not as expected: the pen lines were not added')
s = s.replace('    // Touch events\n    @Override\n', hover).replace(touch, pen)
open(path, 'w').write(s)

# and SDLActivity.java gets the way out for an export: Android's own "share" window, where the user picks Drive,
# mail or whatever else is on the tablet. The files are named by their paths, one per line.
path = path.replace('SDLSurface.java', 'SDLActivity.java')
s = open(path).read()
head = 'public class SDLActivity extends Activity implements View.OnSystemUiVisibilityChangeListener {\n'
share = head + """
    public static void mangakaShare(String paths, String mime) {
        final Activity act = mSingleton;
        if (act == null) return;
        final java.util.ArrayList<android.net.Uri> uris = new java.util.ArrayList<android.net.Uri>();
        for (String p : paths.split("\\n")) {
            if (p.length() == 0) continue;
            uris.add(android.net.Uri.parse("content://" + act.getPackageName() + ".files/" +
                                           android.net.Uri.encode(new java.io.File(p).getName())));
        }
        if (uris.isEmpty()) return;
        final Intent send = new Intent(uris.size() == 1 ? Intent.ACTION_SEND : Intent.ACTION_SEND_MULTIPLE);
        send.setType(mime);
        if (uris.size() == 1) send.putExtra(Intent.EXTRA_STREAM, uris.get(0));
        else send.putParcelableArrayListExtra(Intent.EXTRA_STREAM, uris);
        android.content.ClipData clip = android.content.ClipData.newRawUri("Mangaka", uris.get(0));
        for (int i = 1; i < uris.size(); i++) clip.addItem(new android.content.ClipData.Item(uris.get(i)));
        send.setClipData(clip);
        send.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        act.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                act.startActivity(Intent.createChooser(send, "Export"));
            }
        });
    }
"""
# and the way to a newer version: which one the project's page of releases names as the latest (the page answers with
# the place of that release, the version is the end of it: nothing is sent but the question), and, if the user wants
# it, the package of that release, fetched and handed to Android's own installer.
update = """
    private static volatile String mangakaUp = "";
    private static volatile boolean mangakaUpStop;
    private static final String MANGAKA_RELEASES = "https://github.com/brainlessboy/BrickMangaka/releases/";

    /** "" not known yet, "none" no answer, "tag v1.2.3" the latest, "load 40" so much fetched, "ready", "fail" */
    public static String mangakaUpdateState() {
        return mangakaUp;
    }

    private static java.io.File mangakaUpdateFile(boolean part) {
        java.io.File dir = new java.io.File(mSingleton.getExternalFilesDir(null), "MangaDraw/update");
        dir.mkdirs();
        return new java.io.File(dir, part ? "Mangaka.apk.part" : "Mangaka.apk");
    }

    public static void mangakaUpdateCheck() {
        if (mSingleton == null) { mangakaUp = "none"; return; }
        mangakaUp = "";
        new Thread(new Runnable() {
            @Override
            public void run() {
                String found = "none";
                try {
                    mangakaUpdateFile(false).delete(); /* the package of the last time is not needed any more */
                    mangakaUpdateFile(true).delete();
                    java.net.HttpURLConnection c = (java.net.HttpURLConnection) new java.net.URL(MANGAKA_RELEASES + "latest").openConnection();
                    c.setInstanceFollowRedirects(false);
                    c.setRequestMethod("HEAD");
                    c.setRequestProperty("User-Agent", "Mangaka");
                    c.setConnectTimeout(8000);
                    c.setReadTimeout(8000);
                    String to = c.getHeaderField("Location");
                    c.disconnect();
                    int at = to == null ? -1 : to.lastIndexOf("/tag/");
                    String tag = at < 0 ? "" : to.substring(at + 5);
                    if (tag.matches("v?[0-9]+[.][0-9]+([.][0-9]+)?")) found = "tag " + tag;
                } catch (Exception e) {
                    /* no way out, or no answer: nothing is offered */
                }
                mangakaUp = found;
            }
        }).start();
    }

    public static void mangakaUpdateStop() {
        mangakaUpStop = true;
    }

    public static void mangakaUpdateGet(final String tag) {
        final Activity act = mSingleton;
        if (act == null || !tag.matches("v?[0-9]+[.][0-9]+([.][0-9]+)?")) { mangakaUp = "fail"; return; }
        mangakaUpStop = false;
        mangakaUp = "load 0";
        new Thread(new Runnable() {
            @Override
            public void run() {
                java.io.File part = mangakaUpdateFile(true), whole = mangakaUpdateFile(false);
                try {
                    java.net.HttpURLConnection c = (java.net.HttpURLConnection) new java.net.URL(MANGAKA_RELEASES + "download/" + tag + "/Mangaka.apk").openConnection();
                    c.setRequestProperty("User-Agent", "Mangaka");
                    c.setConnectTimeout(10000);
                    c.setReadTimeout(20000);
                    if (c.getResponseCode() != 200) throw new java.io.IOException("no package");
                    long all = c.getContentLength(), got = 0;
                    java.io.InputStream in = c.getInputStream();
                    java.io.FileOutputStream out = new java.io.FileOutputStream(part);
                    byte[] buf = new byte[65536];
                    int n;
                    while (!mangakaUpStop && (n = in.read(buf)) > 0) {
                        out.write(buf, 0, n);
                        got += n;
                        mangakaUp = "load " + (all > 0 ? Math.min(99, got * 100 / all) : 1);
                    }
                    out.close();
                    in.close();
                    c.disconnect();
                    if (mangakaUpStop) { part.delete(); return; }
                    if (got < 100000 || (all > 0 && got != all) || !part.renameTo(whole)) throw new java.io.IOException("not whole");
                    final Intent put = new Intent(Intent.ACTION_VIEW);
                    put.setDataAndType(android.net.Uri.parse("content://" + act.getPackageName() + ".files/update/Mangaka.apk"),
                                       "application/vnd.android.package-archive");
                    put.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_ACTIVITY_NEW_TASK);
                    act.runOnUiThread(new Runnable() {
                        @Override
                        public void run() {
                            try {
                                act.startActivity(put);
                                mangakaUp = "ready";
                            } catch (Exception e) {
                                mangakaUp = "fail";
                            }
                        }
                    });
                } catch (Exception e) {
                    part.delete();
                    mangakaUp = "fail";
                }
            }
        }).start();
    }
"""
# and the way in for a backup: Android lets the user pick a zip file, which is copied to where the program reads it
pick = """
    private static volatile String mangakaPicked = "";

    /** "" not yet, "ready" the file lies in import/restore.zip, "none" nothing was picked */
    public static String mangakaPickState() {
        return mangakaPicked;
    }

    public static void mangakaPick() {
        final Activity act = mSingleton;
        mangakaPicked = "";
        if (act == null) { mangakaPicked = "none"; return; }
        act.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                try {
                    Intent in = new Intent(Intent.ACTION_GET_CONTENT);
                    in.addCategory(Intent.CATEGORY_OPENABLE);
                    in.setType("*/*");
                    in.putExtra(Intent.EXTRA_MIME_TYPES, new String[] { "application/zip", "application/x-zip-compressed", "application/octet-stream" });
                    act.startActivityForResult(in, 7411);
                } catch (Exception e) {
                    mangakaPicked = "none";
                }
            }
        });
    }

    /** the same for a picture: it lies in import/picture then */
    public static void mangakaPickImage() {
        final Activity act = mSingleton;
        mangakaPicked = "";
        if (act == null) { mangakaPicked = "none"; return; }
        act.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                try {
                    /* Android's photo picker: the tablet's photos, Google Photos, and "browse" for files and Google Drive */
                    Intent in = new Intent(Intent.ACTION_GET_CONTENT);
                    in.addCategory(Intent.CATEGORY_OPENABLE);
                    in.setType("image/*");
                    in.putExtra(Intent.EXTRA_MIME_TYPES, new String[] { "image/png", "image/jpeg" });
                    act.startActivityForResult(in, 7412);
                } catch (Exception e) {
                    mangakaPicked = "none";
                }
            }
        });
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request != 7411 && request != 7412) return;
        final String mangakaTo = request == 7412 ? "picture" : "restore.zip";
        final android.net.Uri uri = result == RESULT_OK && data != null ? data.getData() : null;
        if (uri == null) { android.util.Log.i("Mangaka", "nothing picked, result " + result); mangakaPicked = "none"; return; }
        new Thread(new Runnable() {
            @Override
            public void run() {
                /* a picture goes to the program's inner folder, which is always there and always its own */
                java.io.File dir = mangakaTo.equals("picture") ? getFilesDir() : new java.io.File(getExternalFilesDir(null), "MangaDraw/import");
                java.io.File part = new java.io.File(dir, mangakaTo + ".part"), whole = new java.io.File(dir, mangakaTo);
                try {
                    dir.mkdirs();
                    java.io.InputStream in = getContentResolver().openInputStream(uri);
                    java.io.FileOutputStream out = new java.io.FileOutputStream(part);
                    byte[] buf = new byte[65536];
                    int n;
                    while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
                    out.close();
                    in.close();
                    mangakaPicked = part.renameTo(whole) ? "ready" : "none";
                } catch (Exception e) {
                    android.util.Log.e("Mangaka", "picked file not copied: " + e);
                    part.delete();
                    mangakaPicked = "none";
                }
            }
        }).start();
    }
"""
# and the folder that stays when the program is removed: Documents/Mangaka, where the books are kept once the user has
# allowed the program all files (from Android 11 on; before that the books stay in the program's own folder)
store = """
    /** the folder of the books if the program may use it; "" not allowed yet; "old" this Android has no such thing */
    public static String mangakaStore() {
        try {
            if (android.os.Build.VERSION.SDK_INT < 30) return "old";
            if (!android.os.Environment.isExternalStorageManager()) return "";
            java.io.File d = new java.io.File(android.os.Environment.getExternalStoragePublicDirectory(android.os.Environment.DIRECTORY_DOCUMENTS), "Mangaka");
            d.mkdirs();
            return d.isDirectory() ? d.getAbsolutePath() : "";
        } catch (Throwable e) {
            return "";
        }
    }

    public static void mangakaStoreAsk() {
        final Activity act = mSingleton;
        if (act == null || android.os.Build.VERSION.SDK_INT < 30) return;
        act.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                try {
                    act.startActivity(new Intent("android.settings.MANAGE_APP_ALL_FILES_ACCESS_PERMISSION",
                                                 android.net.Uri.parse("package:" + act.getPackageName())));
                } catch (Exception e) {
                    try {
                        act.startActivity(new Intent("android.settings.MANAGE_ALL_FILES_ACCESS_PERMISSION"));
                    } catch (Exception e2) {
                        /* no such settings: the books stay where they are */
                    }
                }
            }
        });
    }
"""
if s.count(head) != 1:
    sys.exit('SDLActivity.java is not as expected: the share lines were not added')
open(path, 'w').write(s.replace(head, share + update + pick + store))
