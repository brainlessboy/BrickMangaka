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
if s.count(head) != 1:
    sys.exit('SDLActivity.java is not as expected: the share lines were not added')
open(path, 'w').write(s.replace(head, share))
