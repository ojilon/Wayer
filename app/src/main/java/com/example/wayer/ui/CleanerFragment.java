// CleanerFragment.java — home of the file-cleaner utilities.
//
// Duplicates route (file-backed, low-memory):
//   scan() -> NativeEngine.findDuplicatesAsync(root, <module>/duplicates.json)
//   -> Bridge action 10 -> duplicate_finder.cpp (SQLite temp staging -> JSONL)
//   -> DuplicateStore.open(file) on a worker thread (header + page offsets)
//   -> DuplicateAdapter reads pages on demand from DuplicateStore
//   -> RecyclerView scrolls the full list while holding only a few pages.
//
// Selection/move stays user-driven: only explicitly selected rows are kept in
// memory, selecting an entire group is blocked, and moves go to holding/trash.
package com.example.wayer.ui;

import android.app.Activity;
import android.os.Bundle;
import android.view.LayoutInflater;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Toast;

import androidx.annotation.NonNull;
import androidx.appcompat.app.AlertDialog;
import androidx.core.view.GravityCompat;
import androidx.fragment.app.Fragment;
import androidx.recyclerview.widget.GridLayoutManager;
import androidx.recyclerview.widget.LinearLayoutManager;

import com.example.wayer.R;
import com.example.wayer.bridge.NativeCache;
import com.example.wayer.bridge.NativeEngine;
import com.example.wayer.bridge.PathCache;
import com.example.wayer.bridge.PathRegistry;
import com.example.wayer.core.GlassBlur;
import com.example.wayer.core.ThemePrefs;
import com.example.wayer.core.UiChrome;
import com.example.wayer.databinding.FragmentCleanerBinding;
import com.example.wayer.storage.FileMutator;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.util.ArrayList;
import java.util.List;

public class CleanerFragment extends Fragment {

    private static final String ROOT = "/storage/emulated/0";
    private static final String DUPLICATES_JOB = "duplicates";
    private static final String LARGE_JOB = "large-files";
    private static final long LARGE_MIN_BYTES = 10L * 1024 * 1024;

    private FragmentCleanerBinding binding;
    private DuplicateAdapter adapter;
    private DuplicateStore duplicateStore;
    // Incremented for each scan / destroyed view so stale worker callbacks are
    // ignored instead of touching a detached binding.
    private int scanGeneration = 0;

    private FileAdapter largeAdapter;
    private CleanerCardAdapter cardAdapter;
    private final List<CleanerCardAdapter.Card> cards = new ArrayList<>();

    @Override
    public View onCreateView(@NonNull LayoutInflater inflater, ViewGroup container, Bundle saved) {
        binding = FragmentCleanerBinding.inflate(inflater, container, false);

        setupDuplicatesList();
        setupSidebar();
        setupCardGrid();
        setupTabs();

        binding.btnScanDuplicates.setOnClickListener(v -> scan());
        scan();

        largeAdapter = new FileAdapter();
        binding.largeFilesList.setLayoutManager(new LinearLayoutManager(requireContext()));
        binding.largeFilesList.setAdapter(largeAdapter);
        largeAdapter.setOnItemClickListener(new FileAdapter.OnItemClickListener() {
            @Override
            public void onItemClick(FileItem item) {
                FileOpenHelper.open(requireContext(), item.getPath());
            }

            @Override
            public void onItemLongClick(FileItem item) {
                confirmDeleteLarge(item);
            }
        });

        binding.btnScanLarge.setOnClickListener(v -> scanLargeFiles());
        scanLargeFiles();
        return binding.getRoot();
    }

    private void setupDuplicatesList() {
        adapter = new DuplicateAdapter();
        binding.duplicatesList.setLayoutManager(new LinearLayoutManager(requireContext()));
        binding.duplicatesList.setAdapter(adapter);
        binding.duplicatesList.addItemDecoration(
                new GroupDividerDecoration(requireContext(), adapter));

        adapter.setListener(new DuplicateAdapter.Listener() {
            @Override
            public void onOpenRow(DuplicateStore.Row row) {
                FileOpenHelper.open(requireContext(), row.path);
            }

            @Override
            public void onLongPressRow(DuplicateStore.Row row) {
                // Long-press is the discoverable shortcut into multi-select.
                if (!adapter.isSelectionMode()) {
                    adapter.setSelectionMode(true);
                }
                adapter.toggleSelection(row);
            }

            @Override
            public void onSelectionChanged(int count) {
                updateSelectionUi(count);
            }
        });

        binding.btnSelectDuplicates.setOnClickListener(v -> {
            adapter.setSelectionMode(!adapter.isSelectionMode());
            updateSelectionUi(adapter.getSelectedRows().size());
        });
        binding.btnDeleteSelected.setOnClickListener(v -> confirmDeleteSelected());
    }

    // ---------------------------------------------------------------------
    // Duplicate scan + file-backed store opening
    // ---------------------------------------------------------------------

    private void scan() {
        if (binding == null) return;
        String dir = PathRegistry.moduleDir(getContext(), "cleaner");
        if (dir.isEmpty()) {
            binding.duplicatesEmpty.setText("Storage not ready");
            binding.duplicatesEmpty.setVisibility(View.VISIBLE);
            return;
        }

        final String out = dir + "/duplicates.json";
        PathCache.remember(DUPLICATES_JOB, out);
        final int generation = ++scanGeneration;

        binding.duplicatesEmpty.setText("Scanning file storage…");
        binding.duplicatesEmpty.setVisibility(View.VISIBLE);
        binding.btnScanDuplicates.setEnabled(false);
        binding.btnSelectDuplicates.setEnabled(false);
        binding.btnDeleteSelected.setEnabled(false);

        NativeEngine.findDuplicatesAsync(ROOT, out, rawJson -> {
            if (binding == null || getContext() == null || generation != scanGeneration) return;
            binding.btnScanDuplicates.setEnabled(true);

            if ("busy".equals(PathCache.reason(rawJson))) {
                Toast.makeText(getContext(), "Scan already running", Toast.LENGTH_SHORT).show();
                refreshDuplicateControls();
                return;
            }
            final String resultPath = PathCache.envelopePath(rawJson);
            if (resultPath.isEmpty()) {
                binding.duplicatesEmpty.setText("Scan failed");
                binding.duplicatesEmpty.setVisibility(View.VISIBLE);
                refreshDuplicateControls();
                return;
            }
            openDuplicateStoreAsync(new File(resultPath), generation);
        });
    }

    /**
     * Opening the JSONL file scans it once for page offsets and parses only the
     * header; do that off the UI thread so a huge result never blocks the UI.
     */
    private void openDuplicateStoreAsync(File resultFile, int generation) {
        final Activity activity = getActivity();
        if (activity == null) return;

        new Thread(() -> {
            DuplicateStore opened = null;
            String error = null;
            try {
                opened = DuplicateStore.open(resultFile);
            } catch (Exception e) {
                error = e.getMessage();
            }
            final DuplicateStore storeFinal = opened;
            final String errorFinal = error;
            activity.runOnUiThread(() -> {
                if (binding == null || getContext() == null || generation != scanGeneration) {
                    if (storeFinal != null) storeFinal.close();
                    return;
                }
                if (storeFinal == null) {
                    binding.duplicatesEmpty.setText(
                            "Could not read duplicate index" + (errorFinal != null ? ": " + errorFinal : ""));
                    binding.duplicatesEmpty.setVisibility(View.VISIBLE);
                    refreshDuplicateControls();
                    return;
                }
                applyDuplicateStore(storeFinal);
            });
        }, "duplicate-store-open").start();
    }

    private void applyDuplicateStore(DuplicateStore store) {
        if (binding == null) {
            store.close();
            return;
        }
        if (duplicateStore != null) duplicateStore.close();
        duplicateStore = store;
        adapter.setStore(store);
        binding.duplicatesList.scrollToPosition(0);

        DuplicateStore.Header header = store.header();
        boolean empty = store.rowCount() == 0;
        if (empty) {
            binding.duplicatesEmpty.setText("No duplicates found");
            binding.duplicatesEmpty.setVisibility(View.VISIBLE);
            binding.duplicatesSummary.setVisibility(View.GONE);
        } else {
            binding.duplicatesEmpty.setVisibility(View.GONE);
            binding.duplicatesSummary.setVisibility(View.VISIBLE);
            StringBuilder summary = new StringBuilder();
            summary.append(header.duplicateGroups).append(" exact duplicate group(s) · ")
                    .append(header.duplicateFiles).append(" files");
            if (header.reclaimableBytes > 0) {
                summary.append(" · ")
                        .append(FileFormats.formatSize(header.reclaimableBytes))
                        .append(" reclaimable");
            }
            summary.append("\n")
                    .append(header.relatedGroups).append(" related group(s) · ")
                    .append(header.relatedFiles).append(" files · scanned ")
                    .append(header.scannedFiles).append(" files");
            binding.duplicatesSummary.setText(summary.toString());
        }
        updateCardStatus();
        refreshDuplicateControls();
    }

    private void refreshDuplicateControls() {
        if (binding == null) return;
        boolean hasRows = duplicateStore != null && duplicateStore.rowCount() > 0;
        binding.btnSelectDuplicates.setEnabled(hasRows);
        updateSelectionUi(adapter.getSelectedRows().size());
    }

    // ---------------------------------------------------------------------
    // Selection + safe move-to-holding
    // ---------------------------------------------------------------------

    private void updateSelectionUi(int count) {
        if (binding == null || adapter == null) return;
        boolean selecting = adapter.isSelectionMode();
        binding.btnSelectDuplicates.setText(selecting
                ? R.string.btn_cancel_selection
                : R.string.btn_select_duplicates);
        binding.btnDeleteSelected.setEnabled(selecting && count > 0);
        binding.btnDeleteSelected.setText(count > 0
                ? "Move selected (" + count + ")"
                : getString(R.string.btn_move_selected));
    }

    private void confirmDeleteSelected() {
        List<DuplicateStore.Row> selected = adapter.getSelectedRows();
        if (selected.isEmpty()) {
            Toast.makeText(getContext(), "Select at least one file first", Toast.LENGTH_SHORT).show();
            return;
        }

        // Safety: never move every file in a group; at least one copy remains.
        String blockedGroup = adapter.findFullySelectedGroupLabel();
        if (blockedGroup != null) {
            new AlertDialog.Builder(requireContext())
                    .setTitle("Keep at least one copy")
                    .setMessage("You selected every file in " + blockedGroup
                            + ". Leave at least one copy unselected so the whole group is not removed.")
                    .setPositiveButton("OK", null)
                    .show();
            return;
        }

        List<String> targets = new ArrayList<>();
        StringBuilder preview = new StringBuilder();
        for (int i = 0; i < selected.size(); i++) {
            DuplicateStore.Row row = selected.get(i);
            targets.add(row.path);
            if (i < 5) {
                preview.append(row.path).append('\n');
            }
        }
        if (selected.size() > 5) {
            preview.append("… and ").append(selected.size() - 5).append(" more\n");
        }

        String message = "Move " + targets.size()
                + " selected file(s) to holding?\n\n"
                + preview
                + "\nThey are moved to files/wayer/trash, not permanently deleted yet.";
        new AlertDialog.Builder(requireContext())
                .setTitle("Move selected to holding?")
                .setMessage(message)
                .setPositiveButton("Move to holding", (d, w) -> moveSelectedToHolding(targets))
                .setNegativeButton("Cancel", null)
                .show();
    }

    private void moveSelectedToHolding(List<String> targets) {
        if (binding == null) return;
        final Activity activity = getActivity();
        if (activity == null) return;
        final String trashRoot = PathRegistry.root(requireContext()) + "/trash";
        binding.btnDeleteSelected.setEnabled(false);
        binding.btnSelectDuplicates.setEnabled(false);

        new Thread(() -> {
            int okCount = 0;
            int failCount = 0;
            for (String path : targets) {
                FileMutator.Result r = FileMutator.moveToTrash(path, trashRoot);
                if (r.ok) okCount++;
                else failCount++;
            }
            final int okFinal = okCount;
            final int failFinal = failCount;
            activity.runOnUiThread(() -> {
                if (binding == null || getContext() == null) return;
                String msg = "Moved " + okFinal + " file(s) to holding";
                if (failFinal > 0) msg += " · " + failFinal + " failed";
                Toast.makeText(getContext(), msg, Toast.LENGTH_LONG).show();
                if (okFinal > 0) NativeCache.invalidateStatsSnapshot(getContext());
                adapter.setSelectionMode(false);
                scan();
            });
        }, "cleaner-holding").start();
    }

    // ---------------------------------------------------------------------
    // Sidebar, utility cards, tabs (unchanged cleaner chrome)
    // ---------------------------------------------------------------------

    private void setupCardGrid() {
        cards.add(new CleanerCardAdapter.Card(
                "Duplicates", R.drawable.ic_nav_cleaner, "Find repeated files", true));
        cards.add(new CleanerCardAdapter.Card(
                "Large files", R.drawable.ic_file, "Files over 10 MB", true));
        cards.add(new CleanerCardAdapter.Card(
                "More soon", android.R.drawable.ic_menu_add, "New utilities land here", false));

        cardAdapter = new CleanerCardAdapter();
        binding.cleanerGrid.setLayoutManager(new GridLayoutManager(requireContext(), 2));
        binding.cleanerGrid.setAdapter(cardAdapter);
        cardAdapter.submitCards(cards);
        cardAdapter.setOnCardClickListener(position -> {
            if (position == 0) {
                binding.cleanerTabs.check(R.id.tab_duplicates);
                scan();
            } else if (position == 1) {
                binding.cleanerTabs.check(R.id.tab_large);
                scanLargeFiles();
            } else {
                Toast.makeText(getContext(), "More utilities coming", Toast.LENGTH_SHORT).show();
            }
        });
    }

    private void setupTabs() {
        binding.cleanerTabs.addOnButtonCheckedListener((group, checkedId, isChecked) -> {
            if (!isChecked) return;
            if (checkedId == R.id.tab_duplicates) binding.cleanerFlipper.setDisplayedChild(1);
            else if (checkedId == R.id.tab_large) binding.cleanerFlipper.setDisplayedChild(2);
            else binding.cleanerFlipper.setDisplayedChild(0);
        });
        binding.cleanerTabs.check(R.id.tab_utilities);
    }

    private void setupSidebar() {
        binding.btnOpenDuplicatesDrawer.setOnClickListener(v ->
                binding.duplicatesDrawerLayout.openDrawer(GravityCompat.END));

        View panel = binding.duplicatesOptionsSidebar.getRoot();
        binding.duplicatesOptionsSidebar.sidebarTitle.setText("Cleaner options");
        refreshAppearanceLabels();
        GlassBlur.applyFromPrefs(panel, requireContext());

        binding.duplicatesOptionsSidebar.btnTheme.setOnClickListener(v -> {
            String label = ThemePrefs.cycle(requireContext());
            refreshAppearanceLabels();
            if (getActivity() != null) UiChrome.apply(getActivity());
            Toast.makeText(getContext(), "Theme: " + label, Toast.LENGTH_SHORT).show();
        });

        binding.duplicatesOptionsSidebar.btnBlur.setOnClickListener(v -> {
            if (!GlassBlur.isSupported()) {
                Toast.makeText(getContext(), "Blur needs Android 12+", Toast.LENGTH_SHORT).show();
                return;
            }
            boolean on = ThemePrefs.toggleBlur(requireContext());
            GlassBlur.applyFromPrefs(panel, requireContext());
            refreshAppearanceLabels();
            Toast.makeText(getContext(), on ? "Glass blur on" : "Glass blur off", Toast.LENGTH_SHORT).show();
        });
    }

    private void refreshAppearanceLabels() {
        if (binding == null) return;
        String theme = ThemePrefs.currentLabel(requireContext());
        binding.duplicatesOptionsSidebar.themeLabel.setText("Theme: " + theme);
        binding.duplicatesOptionsSidebar.btnTheme.setText("Cycle theme (" + theme + ")");

        boolean blur = ThemePrefs.isBlurEnabled(requireContext());
        String blurTxt = !GlassBlur.isSupported()
                ? "Glass blur: N/A (API < 31)"
                : (blur ? "Glass blur: On" : "Glass blur: Off");
        binding.duplicatesOptionsSidebar.blurLabel.setText(blurTxt);
        binding.duplicatesOptionsSidebar.btnBlur.setText(
                GlassBlur.isSupported() ? "Toggle glass blur" : "Blur unavailable");
    }

    // ---------------------------------------------------------------------
    // Large files utility (still a small top-N list)
    // ---------------------------------------------------------------------

    private void scanLargeFiles() {
        if (binding == null) return;
        String dir = PathRegistry.moduleDir(getContext(), "cleaner");
        if (dir.isEmpty()) {
            binding.largeFilesEmpty.setText("Storage not ready");
            binding.largeFilesEmpty.setVisibility(View.VISIBLE);
            return;
        }
        String out = dir + "/large-files.json";
        PathCache.remember(LARGE_JOB, out);

        binding.largeFilesEmpty.setText("Scanning…");
        binding.largeFilesEmpty.setVisibility(View.VISIBLE);
        binding.btnScanLarge.setEnabled(false);

        NativeEngine.findLargeFilesAsync(ROOT, LARGE_MIN_BYTES, 50, out, rawJson -> {
            if (binding == null) return;
            binding.btnScanLarge.setEnabled(true);
            if ("busy".equals(PathCache.reason(rawJson))) {
                Toast.makeText(getContext(), "Scan already running", Toast.LENGTH_SHORT).show();
                return;
            }
            String content = PathCache.readFile(PathCache.envelopePath(rawJson));
            if (content == null) {
                binding.largeFilesEmpty.setText("Scan failed");
                binding.largeFilesEmpty.setVisibility(View.VISIBLE);
                return;
            }
            renderLargeFilesContent(content);
        });
    }

    private void renderLargeFilesContent(String content) {
        List<FileItem> items = new ArrayList<>();
        try {
            JSONObject root = new JSONObject(content);
            JSONArray files = root.optJSONArray("files");
            if (files != null) {
                for (int i = 0; i < files.length(); i++) {
                    JSONObject o = files.getJSONObject(i);
                    long size = o.optLong("size", 0);
                    items.add(new FileItem(
                            o.getString("name"),
                            o.getString("path"),
                            FileFormats.formatSize(size),
                            false,
                            size
                    ));
                }
            }
        } catch (JSONException e) {
            e.printStackTrace();
            Toast.makeText(getContext(), "Failed to parse large files", Toast.LENGTH_SHORT).show();
        }

        if (items.isEmpty()) {
            binding.largeFilesEmpty.setText("No files ≥ " + FileFormats.formatSize(LARGE_MIN_BYTES));
            binding.largeFilesEmpty.setVisibility(View.VISIBLE);
            largeAdapter.submitList(null);
        } else {
            binding.largeFilesEmpty.setVisibility(View.GONE);
            largeAdapter.submitList(items);
        }
        updateCardStatus();
    }

    private void updateCardStatus() {
        if (cardAdapter == null) return;
        long totalGroups = 0;
        long totalFiles = 0;
        if (duplicateStore != null) {
            DuplicateStore.Header header = duplicateStore.header();
            totalGroups = header.totalGroups();
            totalFiles = header.duplicateFiles + header.relatedFiles;
        }
        cardAdapter.setStatus(0, totalGroups == 0
                ? "No duplicates"
                : totalGroups + " groups · " + totalFiles + " files");
        int largeCount = largeAdapter != null ? largeAdapter.getItemCount() : 0;
        cardAdapter.setStatus(1, largeCount == 0
                ? "Files over 10 MB"
                : largeCount + " files ≥ 10 MB");
    }

    private void confirmDeleteLarge(FileItem item) {
        new AlertDialog.Builder(requireContext())
                .setTitle("Move large file to holding?")
                .setMessage(item.getName() + "\n" + item.getDetails())
                .setPositiveButton("Move to holding", (d, w) -> {
                    String trashRoot = PathRegistry.root(requireContext()) + "/trash";
                    FileMutator.Result r = FileMutator.moveToTrash(item.getPath(), trashRoot);
                    Toast.makeText(getContext(), r.message, Toast.LENGTH_SHORT).show();
                    if (r.ok) {
                        NativeCache.invalidateStatsSnapshot(getContext());
                        scanLargeFiles();
                    }
                })
                .setNegativeButton("Cancel", null)
                .show();
    }

    @Override
    public void onDestroyView() {
        scanGeneration++;
        if (duplicateStore != null) {
            duplicateStore.close();
            duplicateStore = null;
        }
        binding = null;
        super.onDestroyView();
    }
}
