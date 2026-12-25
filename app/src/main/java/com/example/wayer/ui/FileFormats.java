package com.example.wayer.ui;

import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

/** Shared display formatting for cleaner rows (kept in one place for both
 *  the windowed duplicate list and the large-files list). */
final class FileFormats {

    static String formatSize(long bytes) {
        if (bytes < 1024) return bytes + " B";
        if (bytes < 1024 * 1024) return String.format(Locale.US, "%.1f KB", bytes / 1024.0);
        if (bytes < 1024L * 1024 * 1024) {
            return String.format(Locale.US, "%.1f MB", bytes / (1024.0 * 1024));
        }
        return String.format(Locale.US, "%.1f GB", bytes / (1024.0 * 1024 * 1024));
    }

    static String formatDate(long mtimeUnix) {
        if (mtimeUnix <= 0) return "unknown date";
        try {
            SimpleDateFormat f = new SimpleDateFormat("yyyy-MM-dd", Locale.US);
            return f.format(new Date(mtimeUnix * 1000));
        } catch (Exception e) {
            return "unknown date";
        }
    }

    private FileFormats() {}
}
