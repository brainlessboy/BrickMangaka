package io.github.brainlessboy.mangaka;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;

import java.io.File;
import java.io.FileNotFoundException;

/**
 * Lets the app that the user picks in Android's "share" window (Drive, mail, ...) read an exported file.
 * Only the files of the export folder can be read, only by name, and only by the app the user picked.
 * Android's installer reads the package of a newer version in the same way: that one file, under update/.
 */
public class FilesProvider extends ContentProvider {
    private File file(Uri uri) throws FileNotFoundException {
        File dir = new File(getContext().getExternalFilesDir(null), "MangaDraw/export");
        String name = uri.getLastPathSegment();
        java.util.List<String> seg = uri.getPathSegments();
        if (seg.size() == 2) { /* update/Mangaka.apk and nothing else */
            if (!"update".equals(seg.get(0)) || !"Mangaka.apk".equals(name)) throw new FileNotFoundException();
            dir = new File(getContext().getExternalFilesDir(null), "MangaDraw/update");
        } else if (seg.size() != 1) throw new FileNotFoundException();
        if (name == null || name.contains("/") || name.startsWith(".")) throw new FileNotFoundException();
        File f = new File(dir, name);
        if (!f.isFile()) throw new FileNotFoundException(name);
        return f;
    }

    @Override
    public boolean onCreate() {
        return true;
    }

    @Override
    public String getType(Uri uri) {
        String n = String.valueOf(uri.getLastPathSegment());
        return n.endsWith(".apk") ? "application/vnd.android.package-archive" : n.endsWith(".zip") ? "application/zip" : n.endsWith(".pdf") ? "application/pdf" : n.endsWith(".png") ? "image/png" : "application/octet-stream";
    }

    @Override
    public Cursor query(Uri uri, String[] projection, String selection, String[] args, String order) {
        if (projection == null) projection = new String[] { OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE };
        MatrixCursor c = new MatrixCursor(projection);
        try {
            File f = file(uri);
            Object[] row = new Object[projection.length];
            for (int i = 0; i < projection.length; i++) {
                if (OpenableColumns.DISPLAY_NAME.equals(projection[i])) row[i] = f.getName();
                else if (OpenableColumns.SIZE.equals(projection[i])) row[i] = f.length();
            }
            c.addRow(row);
        } catch (FileNotFoundException e) {
            /* no such file: no row */
        }
        return c;
    }

    @Override
    public ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
        return ParcelFileDescriptor.open(file(uri), ParcelFileDescriptor.MODE_READ_ONLY);
    }

    @Override
    public Uri insert(Uri uri, ContentValues values) {
        return null;
    }

    @Override
    public int delete(Uri uri, String selection, String[] args) {
        return 0;
    }

    @Override
    public int update(Uri uri, ContentValues values, String selection, String[] args) {
        return 0;
    }
}
