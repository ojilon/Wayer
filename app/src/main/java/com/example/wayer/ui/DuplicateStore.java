package com.example.wayer.ui;

import android.util.Log;

import org.json.JSONObject;

import java.io.BufferedInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * File-backed reader for the C++ duplicate scan result (v3 JSONL).
 *
 * Route: duplicate_finder.cpp streams:
 *   line 1  = one compact summary header (counts, root, reclaimable bytes)
 *   line 2+ = one JSON object per file row (duplicate or related)
 *
 * Why this class exists:
 *   CleanerFragment used to read the whole result file into a String, parse
 *   one giant JSON document and build a List<FileItem> for every row. That put
 *   every path/group in RAM at once. Here we keep only:
 *     - the summary header,
 *     - one byte offset per PAGE_SIZE rows (8 bytes per page),
 *     - an LRU of at most 4 small parsed pages (4 * 50 rows).
 *   RecyclerView asks for a row by index; the adapter scrolls over the whole
 *   result while actual parsed objects stay bounded.
 */
public final class DuplicateStore {

    private static final String TAG = "DuplicateStore";
    /** Rows parsed per random-access page. Small enough to stay light, big
     *  enough that flinging the list does not re-seek on every row. */
    public static final int PAGE_SIZE = 50;
    private static final int MAX_CACHED_PAGES = 4;

    public static final class Header {
        public final int version;
        public final String root;
        public final long generatedUnix;
        public final long scannedFiles;
        public final long duplicateGroups;
        public final long duplicateFiles;
        public final long relatedGroups;
        public final long relatedFiles;
        public final long totalRows;
        public final long reclaimableBytes;

        Header(JSONObject o) {
            version = o.optInt("version", 0);
            root = o.optString("root", "");
            generatedUnix = o.optLong("generated_unix", 0);
            scannedFiles = o.optLong("scanned_files", 0);
            duplicateGroups = o.optLong("duplicate_groups", 0);
            duplicateFiles = o.optLong("duplicate_files", 0);
            relatedGroups = o.optLong("related_groups", 0);
            relatedFiles = o.optLong("related_files", 0);
            totalRows = o.optLong("total_rows", 0);
            reclaimableBytes = o.optLong("reclaimable_bytes", 0);
        }

        public long totalGroups() {
            return duplicateGroups + relatedGroups;
        }
    }

    /** One row from the result file; only PAGE_SIZE of these are live at once. */
    public static final class Row {
        public final boolean duplicate;
        public final int group;
        public final int groupSize;
        public final boolean keep;
        public final String path;
        public final String folder;
        public final long size;
        public final long mtime;
        public final String key;
        public final boolean dividerBefore;

        Row(JSONObject o) {
            duplicate = "duplicate".equals(o.optString("type", ""));
            group = o.optInt("group", -1);
            groupSize = o.optInt("group_size", 0);
            keep = o.optBoolean("keep", false);
            path = o.optString("path", "");
            folder = o.optString("folder", "");
            size = o.optLong("size", 0);
            mtime = o.optLong("mtime", 0);
            key = o.optString("key", "");
            dividerBefore = o.optBoolean("divider_before", false);
        }

        public String name() {
            int slash = path.lastIndexOf('/');
            if (slash >= 0 && slash + 1 < path.length()) return path.substring(slash + 1);
            return path;
        }
    }

    private final File file;
    private final Header header;
    private final long[] pageOffsets;
    private final int rowCount;
    private final Map<Integer, List<Row>> pageCache =
            new LinkedHashMap<Integer, List<Row>>(8, 0.75f, true) {
                @Override
                protected boolean removeEldestEntry(Map.Entry<Integer, List<Row>> eldest) {
                    return size() > MAX_CACHED_PAGES;
                }
            };

    private DuplicateStore(File file, Header header, long[] pageOffsets, int rowCount) {
        this.file = file;
        this.header = header;
        this.pageOffsets = pageOffsets;
        this.rowCount = rowCount;
    }

    /**
     * Read the header and build the sparse page-offset table in one streaming
     * pass. Runs on a background thread from CleanerFragment; no row strings
     * are kept here.
     */
    public static DuplicateStore open(File file) throws IOException, org.json.JSONException {
        if (file == null || !file.isFile()) {
            throw new IOException("duplicate result file missing");
        }

        Header header;
        long headerEnd;
        try (BufferedInputStream in = new BufferedInputStream(new FileInputStream(file), 64 * 1024)) {
            ByteArrayOutputStream line = new ByteArrayOutputStream(512);
            long absolute = 0;
            int b;
            while ((b = in.read()) != -1) {
                absolute++;
                if (b == '\n') break;
                if (b != '\r') line.write(b);
            }
            if (absolute == 0) throw new IOException("empty duplicate result");
            headerEnd = absolute;
            header = new Header(new JSONObject(new String(line.toByteArray(), StandardCharsets.UTF_8)));
            if (header.version != 3) {
                throw new IOException("unsupported duplicate result version " + header.version);
            }

            List<Long> offsets = new ArrayList<>();
            offsets.add(headerEnd);
            long rowCount = 0;
            long lineBytes = 0;
            long position = headerEnd;
            byte[] buf = new byte[64 * 1024];
            int n;
            while ((n = in.read(buf)) != -1) {
                for (int i = 0; i < n; i++) {
                    position++;
                    int c = buf[i] & 0xFF;
                    if (c == '\n') {
                        if (lineBytes > 0) {
                            rowCount++;
                            lineBytes = 0;
                            if (rowCount % PAGE_SIZE == 0) offsets.add(position);
                        }
                    } else if (c != '\r') {
                        lineBytes++;
                    }
                }
            }
            if (lineBytes > 0) rowCount++;

            int pages = (int) ((rowCount + PAGE_SIZE - 1) / PAGE_SIZE);
            while (offsets.size() > pages) {
                offsets.remove(offsets.size() - 1);
            }
            long[] pageOffsets = new long[offsets.size()];
            for (int i = 0; i < offsets.size(); i++) pageOffsets[i] = offsets.get(i);
            return new DuplicateStore(file, header, pageOffsets, (int) rowCount);
        }
    }

    public Header header() {
        return header;
    }

    public int rowCount() {
        return rowCount;
    }

    /** Fetch one row by display index; parses at most one PAGE_SIZE block. */
    public synchronized Row getRow(int index) {
        if (index < 0 || index >= rowCount) return null;
        int pageIndex = index / PAGE_SIZE;
        if (pageIndex >= pageOffsets.length) return null;
        List<Row> page = pageCache.get(pageIndex);
        if (page == null) {
            page = loadPage(pageIndex);
            pageCache.put(pageIndex, page);
        }
        int within = index % PAGE_SIZE;
        return within < page.size() ? page.get(within) : null;
    }

    private List<Row> loadPage(int pageIndex) {
        int start = pageIndex * PAGE_SIZE;
        int count = Math.min(PAGE_SIZE, rowCount - start);
        List<Row> rows = new ArrayList<>(count);
        try (RandomAccessFile raf = new RandomAccessFile(file, "r")) {
            raf.seek(pageOffsets[pageIndex]);
            for (int i = 0; i < count; i++) {
                String line = readUtf8Line(raf);
                if (line == null || line.isEmpty()) break;
                rows.add(new Row(new JSONObject(line)));
            }
        } catch (Exception e) {
            Log.e(TAG, "Failed to read duplicate page " + pageIndex, e);
            return Collections.emptyList();
        }
        return rows;
    }

    /** Read one '\n'-terminated UTF-8 line without loading the whole file. */
    private static String readUtf8Line(RandomAccessFile raf) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream(256);
        int b;
        boolean any = false;
        while ((b = raf.read()) != -1) {
            any = true;
            if (b == '\n') break;
            if (b != '\r') out.write(b);
        }
        if (!any) return null;
        return new String(out.toByteArray(), StandardCharsets.UTF_8);
    }

    /** Drop cached page objects (the result file itself stays for the next scan). */
    public synchronized void close() {
        pageCache.clear();
    }
}
