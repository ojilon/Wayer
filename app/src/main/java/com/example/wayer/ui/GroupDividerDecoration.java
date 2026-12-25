package com.example.wayer.ui;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Rect;
import android.view.View;

import androidx.annotation.NonNull;
import androidx.core.content.ContextCompat;
import androidx.recyclerview.widget.RecyclerView;

import com.example.wayer.R;

/**
 * Thin divider between groups in the windowed duplicate list.
 *
 * The old list inserted explicit divider rows into a plain List, which does
 * not map cleanly to file-backed row indices. Instead this decoration asks
 * the adapter whether the row at a position starts a new group
 * (row.dividerBefore), reserves a clear gap above that row, and draws the 1dp
 * line in the middle of the gap. Rows themselves are flat
 * (item_duplicate_file.xml), so this line + gap is the group boundary.
 */
public final class GroupDividerDecoration extends RecyclerView.ItemDecoration {

    private final Paint paint = new Paint();
    private final int horizontalInset;
    private final int gap;
    private final DuplicateAdapter adapter;

    public GroupDividerDecoration(Context context, DuplicateAdapter adapter) {
        this.adapter = adapter;
        paint.setColor(ContextCompat.getColor(context, R.color.wayer_outline));
        paint.setStrokeWidth(dp(context, 1));
        horizontalInset = dp(context, 8);
        gap = dp(context, 14);
    }

    private static int dp(Context context, int value) {
        return Math.round(value * context.getResources().getDisplayMetrics().density);
    }

    @Override
    public void getItemOffsets(@NonNull Rect outRect, @NonNull View view,
                               @NonNull RecyclerView parent,
                               @NonNull RecyclerView.State state) {
        int position = parent.getChildAdapterPosition(view);
        if (position == RecyclerView.NO_POSITION) return;
        DuplicateStore.Row row = adapter.getRow(position);
        if (row != null && row.dividerBefore) {
            outRect.top = gap;
        }
    }

    @Override
    public void onDraw(@NonNull Canvas canvas, @NonNull RecyclerView parent,
                       @NonNull RecyclerView.State state) {
        int left = parent.getPaddingLeft() + horizontalInset;
        int right = parent.getWidth() - parent.getPaddingRight() - horizontalInset;
        if (right <= left) return;

        for (int i = 0; i < parent.getChildCount(); i++) {
            View child = parent.getChildAt(i);
            int position = parent.getChildAdapterPosition(child);
            if (position == RecyclerView.NO_POSITION) continue;
            DuplicateStore.Row row = adapter.getRow(position);
            if (row != null && row.dividerBefore) {
                float y = child.getTop() - (gap / 2f);
                canvas.drawLine(left, y, right, y, paint);
            }
        }
    }
}
