// SPDX-License-Identifier: GPL-3.0-or-later

package org.strayloaf.camera;

import android.Manifest;
import android.app.Activity;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.Bitmap;
import android.graphics.Color;
import android.graphics.ColorMatrix;
import android.graphics.ColorMatrixColorFilter;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.SurfaceTexture;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.GradientDrawable.Orientation;
import android.graphics.drawable.RippleDrawable;
import android.content.res.ColorStateList;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.TotalCaptureResult;
import android.hardware.camera2.params.MeteringRectangle;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.Image;
import android.media.ImageReader;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.util.Range;
import android.util.Size;
import android.view.GestureDetector;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.ScaleGestureDetector;
import android.view.Surface;
import android.view.TextureView;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public final class CameraActivity extends Activity {
    private static final int REQUEST_CAMERA = 1;
    private static final int COLOR_ACCENT = 0xFFFFD54F;
    private static final int COLOR_WHITE = 0xFFFFFFFF;
    private static final String TAG = "StrayCamera";

    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final ExecutorService ioExecutor = Executors.newSingleThreadExecutor();

    private FrameLayout root;
    private TextureView textureView;
    private CameraOverlayView overlay;
    private LinearLayout topBar;
    private LinearLayout bottomBar;
    private IconButton flashButton;
    private IconButton motionButton;
    private IconButton settingsButton;
    private IconButton switchButton;
    private ShutterButton shutterButton;
    private GalleryButtonView galleryButton;
    private ZoomSlider zoomSlider;
    private FrameLayout drawerOverlay;
    private LinearLayout drawerPanel;
    private TextView aspectValue;
    private TextView timerValue;
    private GlyphView levelIcon;
    private TextView levelValue;

    private CameraManager cameraManager;
    private CameraCharacteristics characteristics;
    private CameraDevice cameraDevice;
    private CameraCaptureSession captureSession;
    private ImageReader imageReader;
    private Surface previewSurface;
    private SurfaceTexture previewTexture;
    private Size previewSize;
    private Size jpegSize;
    private String cameraId;
    private int sensorOrientation;
    private int effectiveSensorOrientation;
    private int desiredFacing = CameraCharacteristics.LENS_FACING_BACK;
    private boolean frontFacing;
    private boolean opening;
    private boolean sessionCreating;
    private boolean active;
    private boolean capturing;
    private boolean timerActive;
    private int timerRemaining;
    private boolean drawerOpen;

    private boolean afSupported;
    private boolean afTapMode;
    private MeteringRectangle[] afRegions;
    private int afTrigger = CaptureRequest.CONTROL_AF_TRIGGER_IDLE;
    private boolean afTriggerPendingReset;
    private Rect activeArray;
    private final Matrix previewMatrix = new Matrix();

    private float zoom = 1f;
    private float pendingZoom = 1f;
    private int pendingAspect = Prefs.ASPECT_4_3;
    private int pendingQuality = 92;
    private int currentAspect = Prefs.ASPECT_4_3;
    private int timerSeconds;

    private SensorManager sensorManager;
    private Sensor accelerometer;
    private boolean levelEnabled;
    private boolean sensorRegistered;

    private ScaleGestureDetector scaleDetector;
    private GestureDetector tapDetector;
    private float scaleBaseZoom = 1f;

    private final Runnable timerTick = new Runnable() {
        @Override
        public void run() {
            if (!timerActive) {
                return;
            }
            if (timerRemaining <= 1) {
                timerActive = false;
                overlay.setCountdown("");
                captureStill();
            } else {
                timerRemaining--;
                overlay.setCountdown(String.valueOf(timerRemaining));
                mainHandler.postDelayed(this, 1000);
            }
        }
    };

    private final CameraDevice.StateCallback deviceCallback = new CameraDevice.StateCallback() {
        @Override
        public void onOpened(CameraDevice camera) {
            opening = false;
            cameraDevice = camera;
            Log.d(TAG, "camera opened active=" + active + " texture=" + (previewTexture != null));
            if (!active) {
                closeCamera();
                return;
            }
            if (previewTexture != null) {
                startSession();
            }
        }

        @Override
        public void onDisconnected(CameraDevice camera) {
            opening = false;
            closeCamera();
        }

        @Override
        public void onError(CameraDevice camera, int error) {
            opening = false;
            closeCamera();
            toast("相机打开失败：" + error);
        }
    };

    private final TextureView.SurfaceTextureListener surfaceListener =
            new TextureView.SurfaceTextureListener() {
                @Override
                public void onSurfaceTextureAvailable(SurfaceTexture surface, int width, int height) {
                    previewTexture = surface;
                    updatePreviewTransform();
                    if (active) {
                        if (cameraDevice != null) {
                            startSession();
                        } else {
                            requestOrOpenCamera();
                        }
                    }
                }

                @Override
                public void onSurfaceTextureSizeChanged(SurfaceTexture surface, int width, int height) {
                    updatePreviewTransform();
                }

                @Override
                public boolean onSurfaceTextureDestroyed(SurfaceTexture surface) {
                    previewTexture = null;
                    return true;
                }

                @Override
                public void onSurfaceTextureUpdated(SurfaceTexture surface) {
                }
            };

    private final CameraCaptureSession.CaptureCallback previewCallback =
            new CameraCaptureSession.CaptureCallback() {
                @Override
                public void onCaptureCompleted(CameraCaptureSession session,
                                              CaptureRequest request,
                                              TotalCaptureResult result) {
                    if (afTriggerPendingReset) {
                        afTriggerPendingReset = false;
                        mainHandler.post(() -> {
                            if (active && captureSession == session) {
                                startPreviewRequest();
                            }
                        });
                    }
                    if (!afSupported) {
                        return;
                    }
                    Integer state = result.get(CaptureResult.CONTROL_AF_STATE);
                    if (state == null) {
                        return;
                    }
                    switch (state) {
                    case CaptureResult.CONTROL_AF_STATE_PASSIVE_SCAN:
                    case CaptureResult.CONTROL_AF_STATE_ACTIVE_SCAN:
                        overlay.setFocusState(CameraOverlayView.FOCUS_SEARCHING);
                        break;
                    case CaptureResult.CONTROL_AF_STATE_PASSIVE_FOCUSED:
                    case CaptureResult.CONTROL_AF_STATE_FOCUSED_LOCKED:
                        overlay.setFocusState(CameraOverlayView.FOCUS_FOCUSED);
                        break;
                    case CaptureResult.CONTROL_AF_STATE_PASSIVE_UNFOCUSED:
                    case CaptureResult.CONTROL_AF_STATE_NOT_FOCUSED_LOCKED:
                        overlay.setFocusState(CameraOverlayView.FOCUS_FAILED);
                        break;
                    default:
                        break;
                    }
                }
            };

    private final CameraCaptureSession.StateCallback sessionCallback =
            new CameraCaptureSession.StateCallback() {
                @Override
                public void onConfigured(CameraCaptureSession session) {
                    sessionCreating = false;
                    captureSession = session;
                    Log.d(TAG, "session configured");
                    if (active) {
                        startPreviewRequest();
                    }
                }

                @Override
                public void onConfigureFailed(CameraCaptureSession session) {
                    sessionCreating = false;
                    Log.e(TAG, "session configure failed");
                    toast("相机流配置失败");
                }
            };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        hideSystemBars();
        mainHandler.post(this::hideSystemBars);
        cameraManager = (CameraManager) getSystemService(CAMERA_SERVICE);
        buildUi();
        setupGestures();
        setupSensor();
        refreshUiFromPrefs();
    }

    @Override
    protected void onResume() {
        super.onResume();
        active = true;
        refreshUiFromPrefs();
        if (levelEnabled) {
            registerSensor();
        }
        if (textureView.isAvailable()) {
            previewTexture = textureView.getSurfaceTexture();
            updatePreviewTransform();
        }
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(new String[] { Manifest.permission.CAMERA }, REQUEST_CAMERA);
        } else {
            requestOrOpenCamera();
        }
        refreshGalleryThumb();
    }

    @Override
    protected void onPause() {
        active = false;
        cancelTimer();
        closeCamera();
        unregisterSensor();
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        ioExecutor.shutdownNow();
        mainHandler.removeCallbacksAndMessages(null);
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions,
                                           int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == REQUEST_CAMERA) {
            if (grantResults.length > 0 && grantResults[0] == PackageManager.PERMISSION_GRANTED) {
                requestOrOpenCamera();
            } else {
                toast("需要相机权限");
            }
        }
    }

    @Override
    public void onConfigurationChanged(android.content.res.Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        textureView.post(this::updatePreviewTransform);
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            hideSystemBars();
        }
    }

    private void hideSystemBars() {
        getWindow().getDecorView().setSystemUiVisibility(
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                        | View.SYSTEM_UI_FLAG_FULLSCREEN
                        | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                        | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
        getWindow().setStatusBarColor(Color.TRANSPARENT);
        getWindow().setNavigationBarColor(Color.TRANSPARENT);
    }

    private void buildUi() {
        root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);

        textureView = new TextureView(this);
        textureView.setSurfaceTextureListener(surfaceListener);
        root.addView(textureView, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        overlay = new CameraOverlayView(this);
        root.addView(overlay, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        topBar = new LinearLayout(this);
        topBar.setOrientation(LinearLayout.HORIZONTAL);
        topBar.setGravity(Gravity.CENTER_VERTICAL);
        GradientDrawable topScrim = new GradientDrawable(
                Orientation.TOP_BOTTOM, new int[] { 0xB8000000, 0x00000000 });
        topBar.setBackground(topScrim);
        topBar.setPadding(dp(10), dp(6), dp(10), dp(22));

        flashButton = new IconButton(this, Icons.FLASH_OFF, "闪光灯");
        flashButton.setLayoutParams(new LinearLayout.LayoutParams(dp(52), dp(52)));
        flashButton.setOnClickListener(v -> cycleFlash());
        topBar.addView(flashButton);

        motionButton = new IconButton(this, Icons.MOTION, "动态照片开关");
        motionButton.setLayoutParams(new LinearLayout.LayoutParams(dp(52), dp(52)));
        motionButton.setOnClickListener(v -> toggleMotion());
        topBar.addView(motionButton);

        View topSpacer = new View(this);
        topBar.addView(topSpacer, new LinearLayout.LayoutParams(0, 1, 1f));

        settingsButton = new IconButton(this, Icons.SLIDERS, "快捷设置");
        settingsButton.setLayoutParams(new LinearLayout.LayoutParams(dp(52), dp(52)));
        settingsButton.setOnClickListener(v -> toggleDrawer());
        topBar.addView(settingsButton);

        root.addView(topBar, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.TOP));

        bottomBar = new LinearLayout(this);
        bottomBar.setOrientation(LinearLayout.HORIZONTAL);
        bottomBar.setGravity(Gravity.CENTER);
        GradientDrawable bottomScrim = new GradientDrawable(
                Orientation.BOTTOM_TOP, new int[] { 0xC0000000, 0x00000000 });
        bottomBar.setBackground(bottomScrim);
        bottomBar.setPadding(0, dp(24), 0, dp(12));

        FrameLayout gallerySlot = new FrameLayout(this);
        galleryButton = new GalleryButtonView(this);
        FrameLayout.LayoutParams gLp = new FrameLayout.LayoutParams(dp(64), dp(64));
        gLp.gravity = Gravity.CENTER;
        gallerySlot.addView(galleryButton, gLp);
        galleryButton.setOnClickListener(v -> openGallery());
        bottomBar.addView(gallerySlot, new LinearLayout.LayoutParams(0, dp(96), 1f));

        FrameLayout shutterSlot = new FrameLayout(this);
        shutterButton = new ShutterButton(this);
        FrameLayout.LayoutParams sLp = new FrameLayout.LayoutParams(dp(88), dp(88));
        sLp.gravity = Gravity.CENTER;
        shutterSlot.addView(shutterButton, sLp);
        shutterButton.setOnClickListener(v -> onShutterClick());
        bottomBar.addView(shutterSlot, new LinearLayout.LayoutParams(0, dp(96), 1f));

        FrameLayout switchSlot = new FrameLayout(this);
        switchButton = new IconButton(this, Icons.SWITCH, "切换前后摄");
        FrameLayout.LayoutParams wLp = new FrameLayout.LayoutParams(dp(64), dp(64));
        wLp.gravity = Gravity.CENTER;
        switchSlot.addView(switchButton, wLp);
        switchButton.setOnClickListener(v -> switchCamera());
        bottomBar.addView(switchSlot, new LinearLayout.LayoutParams(0, dp(96), 1f));

        root.addView(bottomBar, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM));

        zoomSlider = new ZoomSlider(this);
        zoomSlider.setListener(zoomValue -> {
            zoom = zoomValue;
            updatePreviewTransform();
        });
        FrameLayout.LayoutParams zLp = new FrameLayout.LayoutParams(
                dp(250), ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        zLp.bottomMargin = dp(112);
        root.addView(zoomSlider, zLp);

        buildDrawer();

        root.setOnApplyWindowInsetsListener((v, insets) -> {
            int top = insets.getSystemWindowInsetTop();
            int bottom = insets.getSystemWindowInsetBottom();
            topBar.setPadding(dp(10), top + dp(6), dp(10), dp(22));
            bottomBar.setPadding(0, dp(24), 0, bottom + dp(12));
            FrameLayout.LayoutParams zParams =
                    (FrameLayout.LayoutParams) zoomSlider.getLayoutParams();
            zParams.bottomMargin = bottom + dp(112);
            zoomSlider.setLayoutParams(zParams);
            FrameLayout.LayoutParams dParams =
                    (FrameLayout.LayoutParams) drawerPanel.getLayoutParams();
            dParams.bottomMargin = bottom + dp(124);
            drawerPanel.setLayoutParams(dParams);
            return insets;
        });

        setContentView(root);
    }

    private void buildDrawer() {
        drawerOverlay = new FrameLayout(this);
        drawerOverlay.setBackgroundColor(0x66000000);
        drawerOverlay.setVisibility(View.GONE);
        drawerOverlay.setClickable(true);
        drawerOverlay.setOnClickListener(v -> closeDrawer());

        drawerPanel = new LinearLayout(this);
        drawerPanel.setOrientation(LinearLayout.VERTICAL);
        drawerPanel.setPadding(dp(6), dp(8), dp(6), dp(8));
        GradientDrawable panelBg = new GradientDrawable();
        panelBg.setColor(0xF01C1C1C);
        panelBg.setCornerRadius(dp(22));
        drawerPanel.setBackground(panelBg);
        drawerPanel.setElevation(dp(8));
        drawerPanel.setClickable(true);

        LinearLayout aspectRow = createDrawerRow(Icons.ASPECT);
        aspectValue = (TextView) aspectRow.getChildAt(aspectRow.getChildCount() - 1);
        aspectRow.setOnClickListener(v -> cycleAspect());
        drawerPanel.addView(aspectRow);

        LinearLayout timerRow = createDrawerRow(Icons.TIMER);
        timerValue = (TextView) timerRow.getChildAt(timerRow.getChildCount() - 1);
        timerRow.setOnClickListener(v -> cycleTimer());
        drawerPanel.addView(timerRow);

        LinearLayout levelRow = new LinearLayout(this);
        levelRow.setOrientation(LinearLayout.HORIZONTAL);
        levelRow.setGravity(Gravity.CENTER_VERTICAL);
        levelRow.setPadding(dp(16), dp(10), dp(16), dp(10));
        levelRow.setMinimumHeight(dp(54));
        levelRow.setBackground(new RippleDrawable(
                ColorStateList.valueOf(0x33FFFFFF), null, null));
        levelRow.setClickable(true);
        levelIcon = new GlyphView(this, Icons.LEVEL, COLOR_WHITE);
        levelRow.addView(levelIcon, new LinearLayout.LayoutParams(dp(30), dp(30)));
        View levelSpacer = new View(this);
        levelRow.addView(levelSpacer, new LinearLayout.LayoutParams(0, 1, 1f));
        levelValue = new TextView(this);
        levelValue.setTextColor(COLOR_WHITE);
        levelValue.setTextSize(14);
        levelRow.addView(levelValue, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        levelRow.setOnClickListener(v -> toggleLevel());
        drawerPanel.addView(levelRow);

        LinearLayout settingsRow = createDrawerRow(Icons.GEAR);
        View last = settingsRow.getChildAt(settingsRow.getChildCount() - 1);
        if (last instanceof TextView) {
            ((TextView) last).setText("");
        }
        GlyphView chevron = new GlyphView(this, Icons.CHEVRON, 0x99FFFFFF);
        LinearLayout.LayoutParams cLp = new LinearLayout.LayoutParams(dp(22), dp(22));
        settingsRow.addView(chevron, cLp);
        settingsRow.setOnClickListener(v -> {
            closeDrawer();
            startActivity(new Intent(this, SettingsActivity.class));
        });
        drawerPanel.addView(settingsRow);

        FrameLayout.LayoutParams panelLp = new FrameLayout.LayoutParams(
                dp(320), ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        panelLp.bottomMargin = dp(124);
        drawerOverlay.addView(drawerPanel, panelLp);
        root.addView(drawerOverlay, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
    }

    private LinearLayout createDrawerRow(int iconKind) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(dp(16), dp(10), dp(16), dp(10));
        row.setMinimumHeight(dp(54));
        row.setBackground(new RippleDrawable(
                ColorStateList.valueOf(0x33FFFFFF), null, null));
        row.setClickable(true);

        GlyphView icon = new GlyphView(this, iconKind, COLOR_WHITE);
        row.addView(icon, new LinearLayout.LayoutParams(dp(30), dp(30)));

        View spacer = new View(this);
        row.addView(spacer, new LinearLayout.LayoutParams(0, 1, 1f));

        TextView value = new TextView(this);
        value.setTextColor(COLOR_WHITE);
        value.setTextSize(14);
        row.addView(value, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        return row;
    }

    private void refreshUiFromPrefs() {
        currentAspect = Prefs.aspect(this);
        timerSeconds = Prefs.timer(this);
        levelEnabled = Prefs.level(this);
        int flash = Prefs.flash(this);
        flashButton.setKind(flash == Prefs.FLASH_AUTO ? Icons.FLASH_AUTO
                : flash == Prefs.FLASH_ON ? Icons.FLASH_ON : Icons.FLASH_OFF);
        motionButton.setActive(Prefs.motion(this));
        overlay.setLevelEnabled(levelEnabled);
        if (levelEnabled) {
            registerSensor();
        } else {
            unregisterSensor();
        }
        updateDrawerValues();
    }

    private void updateDrawerValues() {
        if (aspectValue != null) {
            aspectValue.setText(currentAspect == Prefs.ASPECT_16_9 ? "16:9"
                    : currentAspect == Prefs.ASPECT_1_1 ? "1:1" : "4:3");
        }
        if (timerValue != null) {
            timerValue.setText(timerSeconds == 10 ? "10 秒"
                    : timerSeconds == 3 ? "3 秒" : "关");
        }
        if (levelValue != null) {
            levelValue.setText(levelEnabled ? "开" : "关");
            levelIcon.setGlyphColor(levelEnabled ? COLOR_ACCENT : COLOR_WHITE);
        }
    }

    private void setupGestures() {
        scaleDetector = new ScaleGestureDetector(this,
                new ScaleGestureDetector.SimpleOnScaleGestureListener() {
                    @Override
                    public boolean onScaleBegin(ScaleGestureDetector detector) {
                        scaleBaseZoom = zoom;
                        return true;
                    }

                    @Override
                    public boolean onScale(ScaleGestureDetector detector) {
                        float next = Math.max(1f, Math.min(4f,
                                scaleBaseZoom * detector.getScaleFactor()));
                        zoom = next;
                        zoomSlider.setZoom(next);
                        updatePreviewTransform();
                        return true;
                    }
                });
        tapDetector = new GestureDetector(this, new GestureDetector.SimpleOnGestureListener() {
            @Override
            public boolean onDown(MotionEvent e) {
                return true;
            }

            @Override
            public boolean onSingleTapUp(MotionEvent e) {
                onTapToFocus(e.getX(), e.getY());
                return true;
            }
        });
        textureView.setOnTouchListener((v, event) -> {
            scaleDetector.onTouchEvent(event);
            if (!scaleDetector.isInProgress()) {
                tapDetector.onTouchEvent(event);
            }
            return true;
        });
    }

    private void setupSensor() {
        sensorManager = (SensorManager) getSystemService(SENSOR_SERVICE);
        if (sensorManager != null) {
            accelerometer = sensorManager.getDefaultSensor(Sensor.TYPE_ACCELEROMETER);
        }
    }

    private final SensorEventListener sensorListener = new SensorEventListener() {
        @Override
        public void onSensorChanged(SensorEvent event) {
            float x = event.values[0];
            float y = event.values[1];
            int rotation = getWindowManager().getDefaultDisplay().getRotation();
            double angle;
            if (rotation == Surface.ROTATION_90) {
                angle = Math.atan2(y, -x);
            } else if (rotation == Surface.ROTATION_180) {
                angle = Math.atan2(-x, -y);
            } else if (rotation == Surface.ROTATION_270) {
                angle = Math.atan2(-y, x);
            } else {
                angle = Math.atan2(x, y);
            }
            overlay.setRoll((float) Math.toDegrees(angle), true);
        }

        @Override
        public void onAccuracyChanged(Sensor sensor, int accuracy) {
        }
    };

    private void registerSensor() {
        if (sensorManager != null && accelerometer != null && !sensorRegistered) {
            sensorManager.registerListener(sensorListener, accelerometer,
                    SensorManager.SENSOR_DELAY_UI);
            sensorRegistered = true;
        }
    }

    private void unregisterSensor() {
        if (sensorManager != null && sensorRegistered) {
            sensorManager.unregisterListener(sensorListener);
            sensorRegistered = false;
        }
        overlay.setRoll(0, false);
    }

    private void cycleFlash() {
        int mode = (Prefs.flash(this) + 1) % 3;
        Prefs.setFlash(this, mode);
        flashButton.setKind(mode == Prefs.FLASH_AUTO ? Icons.FLASH_AUTO
                : mode == Prefs.FLASH_ON ? Icons.FLASH_ON : Icons.FLASH_OFF);
    }

    private void toggleMotion() {
        boolean next = !Prefs.motion(this);
        Prefs.setMotion(this, next);
        motionButton.setActive(next);
    }

    private void cycleAspect() {
        int next = (currentAspect + 1) % 3;
        Prefs.setAspect(this, next);
        currentAspect = next;
        updateDrawerValues();
        closeDrawer();
        closeCamera();
        requestOrOpenCamera();
        updatePreviewTransform();
    }

    private void cycleTimer() {
        timerSeconds = timerSeconds == 0 ? 3 : timerSeconds == 3 ? 10 : 0;
        Prefs.setTimer(this, timerSeconds);
        updateDrawerValues();
    }

    private void toggleLevel() {
        levelEnabled = !levelEnabled;
        Prefs.setLevel(this, levelEnabled);
        overlay.setLevelEnabled(levelEnabled);
        if (levelEnabled) {
            registerSensor();
        } else {
            unregisterSensor();
        }
        updateDrawerValues();
    }

    private void toggleDrawer() {
        if (drawerOpen) {
            closeDrawer();
        } else {
            updateDrawerValues();
            drawerOpen = true;
            drawerOverlay.setVisibility(View.VISIBLE);
            drawerOverlay.setAlpha(0f);
            drawerPanel.setTranslationY(dp(36));
            drawerOverlay.animate().alpha(1f).setDuration(160).start();
            drawerPanel.animate().translationY(0f).setDuration(180).start();
        }
    }

    private void closeDrawer() {
        if (!drawerOpen) {
            return;
        }
        drawerOpen = false;
        drawerPanel.animate().translationY(dp(28)).setDuration(140).start();
        drawerOverlay.animate().alpha(0f).setDuration(140).withEndAction(() -> {
            if (!drawerOpen) {
                drawerOverlay.setVisibility(View.GONE);
            }
        }).start();
    }

    private void openGallery() {
        startActivity(new Intent(this, GalleryActivity.class));
    }

    private void requestOrOpenCamera() {
        if (!active || opening || cameraDevice != null) {
            return;
        }
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            return;
        }
        if (previewTexture == null && !textureView.isAvailable()) {
            return;
        }
        if (previewTexture == null) {
            previewTexture = textureView.getSurfaceTexture();
        }
        openCamera();
    }

    private void openCamera() {
        if (cameraManager == null) {
            cameraManager = (CameraManager) getSystemService(CAMERA_SERVICE);
        }
        opening = true;
        try {
            String chosenId = null;
            CameraCharacteristics chosenChars = null;
            for (String id : cameraManager.getCameraIdList()) {
                CameraCharacteristics chars = cameraManager.getCameraCharacteristics(id);
                Integer facing = chars.get(CameraCharacteristics.LENS_FACING);
                if (facing != null && facing == desiredFacing) {
                    chosenId = id;
                    chosenChars = chars;
                    break;
                }
            }
            if (chosenId == null) {
                for (String id : cameraManager.getCameraIdList()) {
                    CameraCharacteristics chars = cameraManager.getCameraCharacteristics(id);
                    Integer facing = chars.get(CameraCharacteristics.LENS_FACING);
                    if (chosenId == null) {
                        chosenId = id;
                        chosenChars = chars;
                    } else if (desiredFacing == CameraCharacteristics.LENS_FACING_FRONT
                            && facing != null
                            && facing == CameraCharacteristics.LENS_FACING_FRONT) {
                        chosenId = id;
                        chosenChars = chars;
                        break;
                    }
                }
            }
            if (chosenId == null) {
                opening = false;
                toast("未发现相机");
                return;
            }
            cameraId = chosenId;
            characteristics = chosenChars;
            Integer orientation = characteristics.get(CameraCharacteristics.SENSOR_ORIENTATION);
            sensorOrientation = orientation == null ? 0 : orientation;
            int installDegrees = readInstallOrientationDegrees();
            effectiveSensorOrientation =
                    (sensorOrientation - installDegrees + 360) % 360;
            activeArray = characteristics.get(CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE);
            int[] afModes = characteristics.get(CameraCharacteristics.CONTROL_AF_AVAILABLE_MODES);
            afSupported = false;
            if (activeArray != null && afModes != null) {
                for (int mode : afModes) {
                    if (mode == CaptureRequest.CONTROL_AF_MODE_AUTO
                            || mode == CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE
                            || mode == CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO) {
                        afSupported = true;
                        break;
                    }
                }
            }
            afTapMode = false;
            afRegions = null;
            afTrigger = CaptureRequest.CONTROL_AF_TRIGGER_IDLE;
            afTriggerPendingReset = false;
            overlay.clearFocusIndicator();
            Integer facing = characteristics.get(CameraCharacteristics.LENS_FACING);
            desiredFacing = facing == null ? CameraCharacteristics.LENS_FACING_BACK : facing;
            frontFacing = desiredFacing == CameraCharacteristics.LENS_FACING_FRONT;
            chooseSizes();
            cameraManager.openCamera(cameraId, deviceCallback, mainHandler);
        } catch (Exception e) {
            opening = false;
            Log.e(TAG, "openCamera failed", e);
            toast("无法打开相机：" + e.getMessage());
        }
    }

    private void chooseSizes() {
        StreamConfigurationMap map =
                characteristics.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        if (map == null) {
            return;
        }
        Size[] previewSizes = map.getOutputSizes(SurfaceTexture.class);
        if (previewSizes == null || previewSizes.length == 0) {
            previewSizes = map.getOutputSizes(android.graphics.ImageFormat.YUV_420_888);
        }
        boolean wide = currentAspect == Prefs.ASPECT_16_9;
        float targetAspect = wide ? 16f / 9f : 4f / 3f;
        long targetArea = wide ? 1280L * 720L : 1280L * 960L;
        previewSize = chooseSize(previewSizes, targetAspect, targetArea);
        if (previewSize == null) {
            previewSize = new Size(1280, 720);
        }
        Size[] jpegSizes = map.getOutputSizes(android.graphics.ImageFormat.JPEG);
        jpegSize = findExactSize(jpegSizes, previewSize);
        if (jpegSize == null) {
            jpegSize = previewSize;
        }
    }

    private Size chooseSize(Size[] sizes, float targetAspect, long targetArea) {
        if (sizes == null || sizes.length == 0) {
            return null;
        }
        Size best = null;
        double bestScore = Double.MAX_VALUE;
        for (Size size : sizes) {
            int w = size.getWidth();
            int h = size.getHeight();
            if (w <= 0 || h <= 0) {
                continue;
            }
            float aspect = (float) w / h;
            if (Math.abs(aspect - targetAspect) / targetAspect > 0.025f) {
                continue;
            }
            long area = (long) w * h;
            double score = Math.abs(area - targetArea);
            if (score < bestScore) {
                bestScore = score;
                best = size;
            }
        }
        if (best != null) {
            return best;
        }
        long bestArea = -1;
        for (Size size : sizes) {
            long area = (long) size.getWidth() * size.getHeight();
            if (area > bestArea) {
                bestArea = area;
                best = size;
            }
        }
        return best;
    }

    private Size findExactSize(Size[] sizes, Size target) {
        if (sizes == null || target == null) {
            return null;
        }
        for (Size size : sizes) {
            if (size.getWidth() == target.getWidth() && size.getHeight() == target.getHeight()) {
                return size;
            }
        }
        return null;
    }

    private void startSession() {
        if (cameraDevice == null || previewTexture == null || sessionCreating) {
            return;
        }
        if (previewSize == null || jpegSize == null) {
            chooseSizes();
        }
        Log.d(TAG, "startSession preview=" + previewSize + " jpeg=" + jpegSize);
        sessionCreating = true;
        closeSessionOnly();
        try {
            previewTexture.setDefaultBufferSize(previewSize.getWidth(), previewSize.getHeight());
            previewSurface = new Surface(previewTexture);
            imageReader = ImageReader.newInstance(jpegSize.getWidth(), jpegSize.getHeight(),
                    android.graphics.ImageFormat.JPEG, 2);
            imageReader.setOnImageAvailableListener(this::onJpegAvailable, mainHandler);
            List<Surface> surfaces = new ArrayList<>();
            surfaces.add(previewSurface);
            surfaces.add(imageReader.getSurface());
            cameraDevice.createCaptureSession(surfaces, sessionCallback, mainHandler);
        } catch (Exception e) {
            sessionCreating = false;
            Log.e(TAG, "startSession failed", e);
            toast("相机流创建失败：" + e.getMessage());
        }
        updatePreviewTransform();
    }

    private void closeSessionOnly() {
        if (captureSession != null) {
            captureSession.close();
            captureSession = null;
        }
        if (imageReader != null) {
            imageReader.close();
            imageReader = null;
        }
        if (previewSurface != null) {
            previewSurface.release();
            previewSurface = null;
        }
    }

    private void startPreviewRequest() {
        if (cameraDevice == null || captureSession == null || previewSurface == null) {
            return;
        }
        try {
            CaptureRequest.Builder builder =
                    cameraDevice.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
            builder.addTarget(previewSurface);
            applyCommonControls(builder);
            boolean triggerRequested = afTrigger != CaptureRequest.CONTROL_AF_TRIGGER_IDLE;
            afTrigger = CaptureRequest.CONTROL_AF_TRIGGER_IDLE;
            if (triggerRequested) {
                afTriggerPendingReset = true;
            }
            captureSession.setRepeatingRequest(builder.build(), previewCallback, mainHandler);
        } catch (Exception e) {
            Log.e(TAG, "preview failed", e);
            toast("预览启动失败：" + e.getMessage());
        }
    }

    private void applyCommonControls(CaptureRequest.Builder builder) {
        if (afSupported) {
            if (afTapMode) {
                builder.set(CaptureRequest.CONTROL_AF_MODE,
                        CaptureRequest.CONTROL_AF_MODE_AUTO);
                if (afRegions != null) {
                    builder.set(CaptureRequest.CONTROL_AF_REGIONS, afRegions);
                }
                if (afTrigger != CaptureRequest.CONTROL_AF_TRIGGER_IDLE) {
                    builder.set(CaptureRequest.CONTROL_AF_TRIGGER, afTrigger);
                }
            } else {
                builder.set(CaptureRequest.CONTROL_AF_MODE,
                        CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_PICTURE);
            }
        } else {
            builder.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_OFF);
        }
        int flashMode = Prefs.flash(this);
        int aeMode = flashMode == Prefs.FLASH_ON
                ? CaptureRequest.CONTROL_AE_MODE_ON_ALWAYS_FLASH
                : flashMode == Prefs.FLASH_AUTO
                        ? CaptureRequest.CONTROL_AE_MODE_ON_AUTO_FLASH
                        : CaptureRequest.CONTROL_AE_MODE_ON;
        builder.set(CaptureRequest.CONTROL_AE_MODE, aeMode);
        if (characteristics != null) {
            Range<Integer>[] ranges = characteristics.get(
                    CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
            if (ranges != null) {
                Range<Integer> best = null;
                for (Range<Integer> range : ranges) {
                    if (range == null) {
                        continue;
                    }
                    int low = range.getLower();
                    int high = range.getUpper();
                    if (low <= 0 || high <= 0 || low > high) {
                        continue;
                    }
                    if (best == null || high > best.getUpper()
                            || (high == best.getUpper() && low < best.getLower())) {
                        best = range;
                    }
                }
                if (best != null) {
                    builder.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, best);
                }
            }
        }
    }

    private void closeCamera() {
        cancelTimer();
        overlay.clearFocusIndicator();
        sessionCreating = false;
        opening = false;
        afTriggerPendingReset = false;
        closeSessionOnly();
        if (cameraDevice != null) {
            cameraDevice.close();
            cameraDevice = null;
        }
        capturing = false;
        shutterButton.setBusy(false);
    }

    private void switchCamera() {
        if (opening) {
            return;
        }
        desiredFacing = desiredFacing == CameraCharacteristics.LENS_FACING_FRONT
                ? CameraCharacteristics.LENS_FACING_BACK
                : CameraCharacteristics.LENS_FACING_FRONT;
        closeCamera();
        requestOrOpenCamera();
    }

    private void onShutterClick() {
        if (timerActive) {
            cancelTimer();
            return;
        }
        if (capturing) {
            return;
        }
        if (timerSeconds > 0) {
            startCountdown();
        } else {
            captureStill();
        }
    }

    private void startCountdown() {
        timerActive = true;
        timerRemaining = timerSeconds;
        overlay.setCountdown(String.valueOf(timerRemaining));
        mainHandler.postDelayed(timerTick, 1000);
    }

    private void cancelTimer() {
        if (timerActive) {
            timerActive = false;
            overlay.setCountdown("");
            mainHandler.removeCallbacks(timerTick);
        }
    }

    private void captureStill() {
        if (captureSession == null || cameraDevice == null || imageReader == null) {
            return;
        }
        capturing = true;
        shutterButton.setBusy(true);
        pendingZoom = zoom;
        pendingAspect = currentAspect;
        pendingQuality = Prefs.quality(this);
        try {
            CaptureRequest.Builder builder =
                    cameraDevice.createCaptureRequest(CameraDevice.TEMPLATE_STILL_CAPTURE);
            builder.addTarget(imageReader.getSurface());
            applyCommonControls(builder);
            builder.set(CaptureRequest.JPEG_ORIENTATION, getJpegOrientation());
            builder.set(CaptureRequest.JPEG_QUALITY, (byte) pendingQuality);
            builder.set(CaptureRequest.JPEG_THUMBNAIL_SIZE, new Size(0, 0));
            captureSession.capture(builder.build(), new CameraCaptureSession.CaptureCallback() {
                @Override
                public void onCaptureFailed(CameraCaptureSession session,
                                            CaptureRequest request,
                                            android.hardware.camera2.CaptureFailure failure) {
                    capturing = false;
                    shutterButton.setBusy(false);
                    toast("拍摄失败");
                }
            }, mainHandler);
        } catch (Exception e) {
            capturing = false;
            shutterButton.setBusy(false);
            Log.e(TAG, "capture failed", e);
            toast("无法拍摄：" + e.getMessage());
        }
    }

    private int readInstallOrientationDegrees() {
        try {
            Method method = android.view.Display.class.getMethod("getInstallOrientation");
            Object value = method.invoke(getWindowManager().getDefaultDisplay());
            int rotation = value instanceof Integer ? (Integer) value : 0;
            Log.d(TAG, "installOrientation=" + rotation);
            return rotation * 90;
        } catch (Throwable e) {
            Log.w(TAG, "installOrientation unavailable", e);
            return 0;
        }
    }

    private int getJpegOrientation() {
        int rotation = getWindowManager().getDefaultDisplay().getRotation();
        int degrees = rotation == Surface.ROTATION_90 ? 90
                : rotation == Surface.ROTATION_180 ? 180
                : rotation == Surface.ROTATION_270 ? 270 : 0;
        if (frontFacing) {
            return (effectiveSensorOrientation - degrees + 360) % 360;
        }
        return (effectiveSensorOrientation + degrees) % 360;
    }

    private void onJpegAvailable(ImageReader reader) {
        Image image = null;
        byte[] data = null;
        try {
            image = reader.acquireNextImage();
            if (image == null) {
                return;
            }
            ByteBuffer buffer = image.getPlanes()[0].getBuffer();
            data = new byte[buffer.remaining()];
            buffer.get(data);
        } catch (Exception e) {
            data = null;
        } finally {
            if (image != null) {
                image.close();
            }
        }
        if (data == null) {
            capturing = false;
            shutterButton.setBusy(false);
            return;
        }
        final byte[] jpeg = data;
        final float usedZoom = pendingZoom;
        final int usedAspect = pendingAspect;
        final int usedQuality = pendingQuality;
        ioExecutor.execute(() -> {
            try {
                File saved = ImageStore.saveJpeg(CameraActivity.this, jpeg,
                        usedZoom, usedAspect, usedQuality);
                mainHandler.post(() -> {
                    capturing = false;
                    shutterButton.setBusy(false);
                    refreshGalleryThumb();
                });
            } catch (Exception e) {
                mainHandler.post(() -> {
                    capturing = false;
                    shutterButton.setBusy(false);
                    toast("照片保存失败：" + e.getMessage());
                });
            }
        });
    }

    private void refreshGalleryThumb() {
        File latest = ImageStore.latestPhoto(this);
        if (latest == null) {
            galleryButton.setThumbnail(null);
            return;
        }
        ioExecutor.execute(() -> {
            Bitmap bitmap = ImageStore.loadBitmap(latest, 180);
            mainHandler.post(() -> {
                if (bitmap != null) {
                    galleryButton.setThumbnail(bitmap);
                }
            });
        });
    }

    private void onTapToFocus(float x, float y) {
        if (!afSupported || previewSize == null || activeArray == null) {
            overlay.showFocus(x, y, CameraOverlayView.FOCUS_FOCUSED);
            return;
        }
        MeteringRectangle[] regions = computeAfRegions(x, y);
        if (regions == null) {
            return;
        }
        afRegions = regions;
        afTapMode = true;
        afTrigger = CaptureRequest.CONTROL_AF_TRIGGER_START;
        overlay.showFocus(x, y, CameraOverlayView.FOCUS_SEARCHING);
        if (captureSession != null) {
            startPreviewRequest();
        }
    }

    private MeteringRectangle[] computeAfRegions(float x, float y) {
        if (previewMatrix == null || textureView.getWidth() == 0
                || textureView.getHeight() == 0) {
            return null;
        }
        Matrix inverse = new Matrix();
        if (!previewMatrix.invert(inverse)) {
            return null;
        }
        float[] point = { x, y };
        inverse.mapPoints(point);
        float u = Math.max(0f, Math.min(1f, point[0] / textureView.getWidth()));
        float v = Math.max(0f, Math.min(1f, point[1] / textureView.getHeight()));

        int activeW = activeArray.width();
        int activeH = activeArray.height();
        if (activeW <= 0 || activeH <= 0) {
            return null;
        }
        float previewAspect = (float) previewSize.getWidth() / previewSize.getHeight();
        float activeAspect = (float) activeW / activeH;
        float nx;
        float ny;
        if (previewAspect >= activeAspect) {
            nx = u;
            ny = 0.5f + (v - 0.5f) * (activeAspect / previewAspect);
        } else {
            nx = 0.5f + (u - 0.5f) * (previewAspect / activeAspect);
            ny = v;
        }
        int cx = Math.round(nx * activeW);
        int cy = Math.round(ny * activeH);
        int half = Math.max(120, Math.max(activeW, activeH) / 12);
        int x0 = Math.max(0, cx - half);
        int y0 = Math.max(0, cy - half);
        int x1 = Math.min(activeW, cx + half);
        int y1 = Math.min(activeH, cy + half);
        if (x1 <= x0 || y1 <= y0) {
            return null;
        }
        return new MeteringRectangle[] {
                new MeteringRectangle(x0, y0, x1 - x0, y1 - y0,
                        MeteringRectangle.METERING_WEIGHT_MAX)
        };
    }

    private void updatePreviewTransform() {
        if (previewSize == null || textureView.getWidth() == 0 || textureView.getHeight() == 0) {
            return;
        }
        int viewWidth = textureView.getWidth();
        int viewHeight = textureView.getHeight();
        int rotation = getWindowManager().getDefaultDisplay().getRotation();
        int displayDegrees = rotation == Surface.ROTATION_90 ? 90
                : rotation == Surface.ROTATION_180 ? 180
                : rotation == Surface.ROTATION_270 ? 270 : 0;
        int angle = (sensorOrientation - displayDegrees + 360) % 360;

        Matrix matrix = new Matrix();
        RectF viewRect = new RectF(0, 0, viewWidth, viewHeight);
        float cx = viewRect.centerX();
        float cy = viewRect.centerY();
        float previewW = previewSize.getWidth();
        float previewH = previewSize.getHeight();
        float extra = (currentAspect == Prefs.ASPECT_1_1) ? 4f / 3f : 1f;
        float scale = Math.max(viewWidth / previewW, viewHeight / previewH) * zoom * extra;

        if (angle == 90 || angle == 270) {
            RectF bufferRect = new RectF(0, 0, previewH, previewW);
            bufferRect.offset(cx - bufferRect.centerX(), cy - bufferRect.centerY());
            matrix.setRectToRect(viewRect, bufferRect, Matrix.ScaleToFit.FILL);
            matrix.postScale(scale, scale, cx, cy);
            matrix.postRotate(angle, cx, cy);
        } else {
            RectF bufferRect = new RectF(0, 0, previewW, previewH);
            bufferRect.offset(cx - bufferRect.centerX(), cy - bufferRect.centerY());
            matrix.setRectToRect(viewRect, bufferRect, Matrix.ScaleToFit.FILL);
            matrix.postScale(scale, scale, cx, cy);
            if (angle == 180) {
                matrix.postRotate(180, cx, cy);
            }
        }
        if (frontFacing) {
            matrix.postScale(-1f, 1f, cx, cy);
        }
        previewMatrix.set(matrix);
        textureView.setTransform(matrix);
    }

    private void toast(String text) {
        Toast.makeText(this, text, Toast.LENGTH_SHORT).show();
    }

    private int dp(int value) {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }
}
