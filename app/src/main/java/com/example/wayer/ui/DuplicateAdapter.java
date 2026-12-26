package com.example.wayer.ui;

import android.view.LayoutInflater;
import android.view.View;
import android.view.ViewGroup;
import android.widget.CheckBox;
import android.widget.ImageView;
import android.widget.TextView;

import androidx.annotation.NonNull;
import androidx.recyclerview.widget.RecyclerView;

import com.example.wayer.R;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * Windowed RecyclerView adapter for the file-backed duplicate index.
 *
 * The adapter's item count is the full row count from DuplicateStore, but it
 * never holds the whole list: each bind position asks DuplicateStore for one
 * row (which pages 50 rows from disk with a 4-page LRU). Only selected rows
 * are remembered in memory, because those are what the user explicitly chose
 * to move to holding.
 */
public final class DuplicateAdapter extends RecyclerView.Adapter<DuplicateAdapter.VH> {

    public interface Listener {
        void onOpenRow(DuplicateStore.Row row);
        void onLongPressRow(DuplicateStore.Row row);
        void onSelectionChanged(int count);
    }

    private DuplicateStore store;
    private Listener listener;
    private boolean selectionMode;
    private final Map<String, DuplicateStore.Row> selected = new LinkedHashMap<>();

    public void setListener(Listener listener) {
        this.listener = listener;
    }

    /** Swap in a freshly opened result file; clears old store/selection. */
    public void setStore(DuplicateStore store) {
        this.store = store;
        selectionMode = false;
        selected.clear();
        notifyDataSetChanged();
        if (listener != null) listener.onSelectionChanged(0);
    }

    /** Used by GroupDividerDecoration to decide whether a row starts a group. */
    public DuplicateStore.Row getRow(int position) {
        return store != null ? store.getRow(position) : null;
    }

    public boolean isSelectionMode() {
        return selectionMode;
    }

    public void setSelectionMode(boolean on) {
        selectionMode = on;
        if (!on) selected.clear();
        notifyDataSetChanged();
        if (listener != null) listener.onSelectionChanged(selected.size());
    }

    public void toggleSelection(DuplicateStore.Row row) {
        if (row == null) return;
        if (selected.remove(row.path) == null) {
            selected.put(row.path, row);
        }
        notifyDataSetChanged();
        if (listener != null) listener.onSelectionChanged(selected.size());
    }

    public List<DuplicateStore.Row> getSelectedRows() {
        return new ArrayList<>(selected.values());
    }

    /** Returns a user-facing group label when every file in a group is
     *  selected, otherwise null. Safety rule: never move the whole group. */
    public String findFullySelectedGroupLabel() {
        if (selected.isEmpty()) return null;
        Map<Integer, Integer> counts = new HashMap<>();
        for (DuplicateStore.Row row : selected.values()) {
            counts.merge(row.group, 1, Integer::sum);
        }
        for (DuplicateStore.Row row : selected.values()) {
            int count = counts.getOrDefault(row.group, 0);
            if (row.groupSize > 0 && count >= row.groupSize) {
                return row.duplicate
                        ? "a duplicate group"
                        : "the related group '" + row.key + "'";
            }
        }
        return null;
    }

    @Override
    public int getItemCount() {
        return store != null ? store.rowCount() : 0;
    }

    @NonNull
    @Override
    public VH onCreateViewHolder(@NonNull ViewGroup parent, int viewType) {
        // Dedicated flat row (item_duplicate_file.xml): no card/button
        // surface, so group dividers stay the visual boundary between files.
        View view = LayoutInflater.from(parent.getContext())
                .inflate(R.layout.item_duplicate_file, parent, false);
        return new VH(view);
    }

    @Override
    public void onBindViewHolder(@NonNull VH holder, int position) {
        DuplicateStore.Row row = store != null ? store.getRow(position) : null;
        if (row == null) return;

        holder.name.setText(row.name());
        holder.details.setText(detailsFor(row));
        holder.icon.setImageResource(iconFor(row.name()));
        holder.selectBox.setVisibility(selectionMode ? View.VISIBLE : View.GONE);
        holder.selectBox.setChecked(selected.containsKey(row.path));
        // Chevron is the at-rest tap cue; in selection mode the checkbox
        // takes its place so the row stays uncluttered.
        holder.chevron.setVisibility(selectionMode ? View.GONE : View.VISIBLE);

        holder.itemView.setOnClickListener(v -> {
            if (selectionMode) {
                toggleSelection(row);
            } else if (listener != null) {
                listener.onOpenRow(row);
            }
        });
        holder.itemView.setOnLongClickListener(v -> {
            if (listener != null) listener.onLongPressRow(row);
            return true;
        });
    }

    private static String detailsFor(DuplicateStore.Row row) {
        // Folder comes first so two same-named files from different projects
        // are visibly different even when the line ellipsizes.
        String folder = row.folder.isEmpty() ? "Storage root" : row.folder;
        String size = FileFormats.formatSize(row.size);
        String date = FileFormats.formatDate(row.mtime);
        if (row.duplicate) {
            String role = row.keep ? "Keeper" : "Copy";
            return role + " of " + row.groupSize + " · " + folder + " · " + size + " · " + date;
        }
        return "Related '" + row.key + "' · " + folder + " · " + size + " · " + date;
    }

    private static int iconFor(String name) {
        String lower = name.toLowerCase(Locale.US);
        int dot = lower.lastIndexOf('.');
        String ext = dot >= 0 ? lower.substring(dot + 1) : "";
        return switch (ext) {
            case "png", "jpg", "jpeg", "gif", "webp", "bmp", "heic" -> R.drawable.ic_file_image;
            case "mp4", "mkv", "avi", "mov", "webm", "3gp" -> R.drawable.ic_file_video;
            case "mp3", "wav", "flac", "aac", "ogg", "m4a" -> R.drawable.ic_file_audio;
            case "pdf", "doc", "docx", "txt", "md", "rtf", "odt" -> R.drawable.ic_file_doc;
            default -> R.drawable.ic_file;
        };
    }

    static final class VH extends RecyclerView.ViewHolder {
        final ImageView icon;
        final TextView name;
        final TextView details;
        final ImageView chevron;
        final CheckBox selectBox;

        VH(@NonNull View itemView) {
            super(itemView);
            icon = itemView.findViewById(R.id.file_icon);
            name = itemView.findViewById(R.id.file_name);
            details = itemView.findViewById(R.id.file_details);
            chevron = itemView.findViewById(R.id.row_chevron);
            selectBox = itemView.findViewById(R.id.row_checkbox);
        }
    }
}
