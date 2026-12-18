// SPDX-License-Identifier: GPL-3.0-or-later
// 相册：网格缩略图与全屏查看、删除。

package org.strayloaf.camera;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.LruCache;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.AbsListView;
import android.widget.BaseAdapter;
import android.widget.FrameLayout;
import android.widget.GridView;
import android.widget.ImageView;
import android.widget.LinearLayout;

import java.io.File;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

final class GalleryActivity extends Activity {
    private final List<File> photos = new ArrayList<>();
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final ExecutorService loader = Executors.newFixedThreadPool(2);
    private final LruCache<String, Bitmap> cache = new LruCache<>(24);
    private GridView grid;
    private BaseAdapter adapter;
    private FrameLayout viewer;
    private ImageView viewerImage;
    private IconButton deleteButton;
    private File currentFile;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().setStatusBarColor(Color.TRANSPARENT);
        getWindow().setNavigationBarColor(Color.TRANSPARENT);
        hideSystemBars();

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);

        grid = new GridView(this);
        grid.setBackgroundColor(Color.BLACK);
        grid.setNumColumns(4);
        grid.setHorizontalSpacing(dp(2));
        grid.setVerticalSpacing(dp(2));
        grid.setStretchMode(GridView.STRETCH_COLUMN_WIDTH);
        grid.setPadding(dp(2), dp(66), dp(2), dp(16));
        grid.setClipToPadding(false);
        grid.setSelector(android.R.color.transparent);
        adapter = new PhotoAdapter();
        grid.setAdapter(adapter);
        root.addView(grid, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        View empty = new View(this) {
            private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
            @Override
            protected void onDraw(Canvas canvas) {
                super.onDraw(canvas);
                paint.setColor(0x40FFFFFF);
                Icons.draw(canvas, Icons.GALLERY, getWidth() / 2f, getHeight() / 2f,
                        dp(72), paint);
            }
        };
        empty.setVisibility(View.GONE);
        root.addView(empty, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        IconButton back = new IconButton(this, Icons.BACK, "返回");
        FrameLayout.LayoutParams backLp = new FrameLayout.LayoutParams(dp(56), dp(56),
                Gravity.TOP | Gravity.START);
        backLp.setMargins(dp(8), dp(8), 0, 0);
        back.setOnClickListener(v -> finish());
        root.addView(back, backLp);

        grid.setOnItemClickListener((parent, view, position, id) -> {
            if (position >= 0 && position < photos.size()) {
                showViewer(photos.get(position));
            }
        });

        viewer = new FrameLayout(this);
        viewer.setBackgroundColor(Color.BLACK);
        viewer.setVisibility(View.GONE);
        viewerImage = new ImageView(this);
        viewerImage.setScaleType(ImageView.ScaleType.FIT_CENTER);
        viewer.setClickable(true);
        viewer.setOnClickListener(v -> closeViewer());
        viewer.addView(viewerImage, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        IconButton viewerBack = new IconButton(this, Icons.BACK, "返回");
        FrameLayout.LayoutParams vbLp = new FrameLayout.LayoutParams(dp(56), dp(56),
                Gravity.TOP | Gravity.START);
        vbLp.setMargins(dp(8), dp(8), 0, 0);
        viewerBack.setOnClickListener(v -> closeViewer());
        viewer.addView(viewerBack, vbLp);
        deleteButton = new IconButton(this, Icons.TRASH, "删除");
        FrameLayout.LayoutParams delLp = new FrameLayout.LayoutParams(dp(56), dp(56),
                Gravity.TOP | Gravity.END);
        delLp.setMargins(0, dp(8), dp(8), 0);
        deleteButton.setOnClickListener(v -> confirmDelete());
        viewer.addView(deleteButton, delLp);
        root.addView(viewer, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        setContentView(root);
        this.emptyView = empty;
    }

    private View emptyView;

    @Override
    protected void onResume() {
        super.onResume();
        refresh();
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        loader.shutdownNow();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            hideSystemBars();
        }
    }

    @Override
    public void onBackPressed() {
        if (viewer.getVisibility() == View.VISIBLE) {
            closeViewer();
            return;
        }
        super.onBackPressed();
    }

    private void refresh() {
        photos.clear();
        photos.addAll(ImageStore.listPhotos(this));
        emptyView.setVisibility(photos.isEmpty() ? View.VISIBLE : View.GONE);
        grid.setVisibility(photos.isEmpty() ? View.GONE : View.VISIBLE);
        adapter.notifyDataSetChanged();
    }

    private void showViewer(File file) {
        currentFile = file;
        viewerImage.setImageDrawable(null);
        viewer.setVisibility(View.VISIBLE);
        int max = Math.max(getResources().getDisplayMetrics().widthPixels,
                getResources().getDisplayMetrics().heightPixels);
        loader.execute(() -> {
            Bitmap bitmap = ImageStore.loadBitmap(file, max);
            mainHandler.post(() -> {
                if (currentFile == file && viewer.getVisibility() == View.VISIBLE) {
                    viewerImage.setImageBitmap(bitmap);
                } else if (bitmap != null) {
                    bitmap.recycle();
                }
            });
        });
    }

    private void closeViewer() {
        currentFile = null;
        viewer.setVisibility(View.GONE);
        viewerImage.setImageDrawable(null);
    }

    private void confirmDelete() {
        File file = currentFile;
        if (file == null) {
            return;
        }
        new AlertDialog.Builder(this)
                .setMessage("删除这张照片？")
                .setNegativeButton("取消", null)
                .setPositiveButton("删除", (dialog, which) -> {
                    file.delete();
                    cache.remove(file.getAbsolutePath());
                    closeViewer();
                    refresh();
                })
                .show();
    }

    private void hideSystemBars() {
        getWindow().getDecorView().setSystemUiVisibility(
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                        | View.SYSTEM_UI_FLAG_FULLSCREEN
                        | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                        | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }

    private final class PhotoAdapter extends BaseAdapter {
        @Override
        public int getCount() {
            return photos.size();
        }

        @Override
        public Object getItem(int position) {
            return photos.get(position);
        }

        @Override
        public long getItemId(int position) {
            return position;
        }

        @Override
        public View getView(int position, View convertView, ViewGroup parent) {
            SquareImageView image;
            if (convertView instanceof SquareImageView) {
                image = (SquareImageView) convertView;
            } else {
                image = new SquareImageView(GalleryActivity.this);
                image.setBackgroundColor(0xFF161616);
                image.setLayoutParams(new AbsListView.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT, dp(120)));
            }
            File file = photos.get(position);
            String key = file.getAbsolutePath();
            Bitmap cached = cache.get(key);
            if (cached != null && !cached.isRecycled()) {
                image.setImageBitmap(cached);
            } else {
                image.setImageDrawable(null);
                int target = dp(240);
                loader.execute(() -> {
                    Bitmap bitmap = ImageStore.loadBitmap(file, target);
                    if (bitmap != null) {
                        cache.put(key, bitmap);
                        mainHandler.post(() -> {
                            if (position < photos.size()
                                    && photos.get(position).equals(file)) {
                                notifyDataSetChanged();
                            }
                        });
                    }
                });
            }
            return image;
        }
    }
}
