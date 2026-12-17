// SPDX-License-Identifier: GPL-3.0-or-later
// 定位时区 provider：周期性做一次单次 GPS 定位，按离线边界表上报时区建议。

package org.strayloaf.dby.timezone;

import android.Manifest;
import android.content.pm.PackageManager;
import android.location.Location;
import android.location.LocationListener;
import android.location.LocationManager;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.service.timezone.TimeZoneProviderService;
import android.service.timezone.TimeZoneProviderStatus;
import android.service.timezone.TimeZoneProviderSuggestion;
import android.util.Log;

import java.io.IOException;
import java.util.Collections;

public final class TimeZoneProvider extends TimeZoneProviderService {
    private static final String TAG = "StrayLoafTz";
    // 时区只在跨区移动之后变化，周期定位控制在半小时一次，避免 GNSS HAL 常驻耗电。
    private static final long CYCLE_INTERVAL_MILLIS = 30 * 60 * 1000L;
    private static final long FIX_TIMEOUT_MILLIS = 2 * 60 * 1000L;
    private static final long LAST_KNOWN_MAX_AGE_NANOS = 10 * 60 * 1_000_000_000L;
    // 权限由 init 在 sys.boot_completed 授予，provider 启动早于它，短间隔重试到权限就位。
    private static final long PERMISSION_RETRY_MILLIS = 5_000L;
    private static final int PERMISSION_RETRY_LIMIT = 12;

    private final Handler handler = new Handler(Looper.getMainLooper());
    private TimeZoneDatabase database;
    private IOException loadError;
    private LocationManager locationManager;
    private LocationListener locationListener;
    private Runnable fixTimeout;
    private Runnable nextCycle;
    private boolean active;
    private int permissionRetries;

    @Override
    public void onCreate() {
        super.onCreate();
        locationManager = getSystemService(LocationManager.class);
        try {
            database = TimeZoneDatabase.load(this);
        } catch (IOException e) {
            loadError = e;
            Log.e(TAG, "读取离线时区边界失败", e);
        }
    }

    @Override
    public void onStartUpdates(long initializationTimeoutMillis) {
        handler.post(() -> startOnMain(initializationTimeoutMillis));
    }

    @Override
    public void onStopUpdates() {
        handler.post(this::stopOnMain);
    }

    private void startOnMain(long initializationTimeoutMillis) {
        if (active) return;
        if (loadError != null) {
            reportPermanentFailure(loadError);
            return;
        }
        if (locationManager == null) {
            reportPermanentFailure(new IllegalStateException("LocationManager 不可用"));
            return;
        }
        active = true;
        if (!hasLocationPermission()) {
            handleMissingPermission();
            return;
        }
        permissionRetries = 0;
        try {
            if (!locationManager.isLocationEnabled()) {
                reportUncertain(status(TimeZoneProviderStatus.DEPENDENCY_STATUS_BLOCKED_BY_SETTINGS,
                        TimeZoneProviderStatus.OPERATION_STATUS_NOT_APPLICABLE));
                scheduleNextCycle(CYCLE_INTERVAL_MILLIS);
                return;
            }
            Location last = bestLastKnownLocation();
            if (last != null) {
                publishLocation(last);
                scheduleNextCycle(CYCLE_INTERVAL_MILLIS);
                return;
            }
            long timeout = Math.min(FIX_TIMEOUT_MILLIS, Math.max(5_000L,
                    initializationTimeoutMillis - 5_000L));
            requestSingleFix(timeout);
        } catch (SecurityException e) {
            Log.w(TAG, "定位权限尚未生效: " + e.getMessage());
            handleMissingPermission();
        }
    }

    private boolean hasLocationPermission() {
        return checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION)
                == PackageManager.PERMISSION_GRANTED
                || checkSelfPermission(Manifest.permission.ACCESS_COARSE_LOCATION)
                == PackageManager.PERMISSION_GRANTED;
    }

    private void handleMissingPermission() {
        cancelFixRequest();
        reportUncertain(status(TimeZoneProviderStatus.DEPENDENCY_STATUS_BLOCKED_BY_SETTINGS,
                TimeZoneProviderStatus.OPERATION_STATUS_NOT_APPLICABLE));
        long delay = permissionRetries < PERMISSION_RETRY_LIMIT
                ? PERMISSION_RETRY_MILLIS : CYCLE_INTERVAL_MILLIS;
        permissionRetries++;
        scheduleNextCycle(delay);
    }

    private void stopOnMain() {
        active = false;
        cancelFixRequest();
        if (nextCycle != null) {
            handler.removeCallbacks(nextCycle);
            nextCycle = null;
        }
    }

    private Location bestLastKnownLocation() {
        Location best = null;
        long now = SystemClock.elapsedRealtimeNanos();
        String[] providers = {
                LocationManager.GPS_PROVIDER,
                LocationManager.FUSED_PROVIDER,
                LocationManager.PASSIVE_PROVIDER,
        };
        for (String provider : providers) {
            Location location = locationManager.getLastKnownLocation(provider);
            if (!hasCoordinates(location)) continue;
            long age = now - location.getElapsedRealtimeNanos();
            if (age > LAST_KNOWN_MAX_AGE_NANOS) continue;
            if (best == null
                    || location.getElapsedRealtimeNanos() > best.getElapsedRealtimeNanos()) {
                best = location;
            }
        }
        return best;
    }

    private void requestSingleFix(long timeoutMillis) {
        cancelFixRequest();
        if (!locationManager.isProviderEnabled(LocationManager.GPS_PROVIDER)) {
            reportUncertain(status(TimeZoneProviderStatus.DEPENDENCY_STATUS_BLOCKED_BY_SETTINGS,
                    TimeZoneProviderStatus.OPERATION_STATUS_NOT_APPLICABLE));
            scheduleNextCycle(CYCLE_INTERVAL_MILLIS);
            return;
        }
        locationListener = new LocationListener() {
            @Override
            public void onLocationChanged(Location location) {
                if (!active) return;
                cancelFixRequest();
                permissionRetries = 0;
                publishLocation(location);
                scheduleNextCycle(CYCLE_INTERVAL_MILLIS);
            }

            @Override
            public void onProviderDisabled(String provider) {
                if (!active) return;
                cancelFixRequest();
                reportUncertain(status(
                        TimeZoneProviderStatus.DEPENDENCY_STATUS_BLOCKED_BY_SETTINGS,
                        TimeZoneProviderStatus.OPERATION_STATUS_NOT_APPLICABLE));
                scheduleNextCycle(CYCLE_INTERVAL_MILLIS);
            }
        };
        fixTimeout = () -> {
            if (!active) return;
            cancelFixRequest();
            reportUncertain(status(
                    TimeZoneProviderStatus.DEPENDENCY_STATUS_TEMPORARILY_UNAVAILABLE,
                    TimeZoneProviderStatus.OPERATION_STATUS_FAILED));
            scheduleNextCycle(CYCLE_INTERVAL_MILLIS);
        };
        locationManager.requestLocationUpdates(LocationManager.GPS_PROVIDER, 0L, 0f,
                locationListener, Looper.getMainLooper());
        handler.postDelayed(fixTimeout, timeoutMillis);
    }

    private void cancelFixRequest() {
        if (locationListener != null) {
            locationManager.removeUpdates(locationListener);
            locationListener = null;
        }
        if (fixTimeout != null) {
            handler.removeCallbacks(fixTimeout);
            fixTimeout = null;
        }
    }

    private void scheduleNextCycle(long delayMillis) {
        if (!active) return;
        if (nextCycle != null) handler.removeCallbacks(nextCycle);
        nextCycle = () -> {
            nextCycle = null;
            if (!active) return;
            try {
                if (!hasLocationPermission()) {
                    handleMissingPermission();
                    return;
                }
                if (!locationManager.isLocationEnabled()) {
                    reportUncertain(status(
                            TimeZoneProviderStatus.DEPENDENCY_STATUS_BLOCKED_BY_SETTINGS,
                            TimeZoneProviderStatus.OPERATION_STATUS_NOT_APPLICABLE));
                    scheduleNextCycle(CYCLE_INTERVAL_MILLIS);
                    return;
                }
                Location last = bestLastKnownLocation();
                if (last != null) {
                    publishLocation(last);
                    scheduleNextCycle(CYCLE_INTERVAL_MILLIS);
                    return;
                }
                requestSingleFix(FIX_TIMEOUT_MILLIS);
            } catch (SecurityException e) {
                Log.w(TAG, "定时定位权限尚未生效: " + e.getMessage());
                handleMissingPermission();
            }
        };
        handler.postDelayed(nextCycle, delayMillis);
    }

    private static boolean hasCoordinates(Location location) {
        if (location == null) return false;
        double latitude = location.getLatitude();
        double longitude = location.getLongitude();
        return Double.isFinite(latitude) && Double.isFinite(longitude)
                && latitude >= -90.0 && latitude <= 90.0
                && longitude >= -180.0 && longitude <= 180.0;
    }

    private void publishLocation(Location location) {
        if (!hasCoordinates(location)) {
            reportUncertain(status(
                    TimeZoneProviderStatus.DEPENDENCY_STATUS_TEMPORARILY_UNAVAILABLE,
                    TimeZoneProviderStatus.OPERATION_STATUS_FAILED));
            return;
        }
        String zoneId = database.lookup(location.getLatitude(), location.getLongitude());
        if (zoneId == null) {
            reportUncertain(status(TimeZoneProviderStatus.DEPENDENCY_STATUS_OK,
                    TimeZoneProviderStatus.OPERATION_STATUS_FAILED));
            return;
        }
        long elapsedMillis = location.getElapsedRealtimeNanos() / 1_000_000L;
        if (elapsedMillis <= 0) elapsedMillis = SystemClock.elapsedRealtime();
        TimeZoneProviderSuggestion suggestion = new TimeZoneProviderSuggestion.Builder()
                .setTimeZoneIds(Collections.singletonList(zoneId))
                .setElapsedRealtimeMillis(elapsedMillis)
                .build();
        reportSuggestion(suggestion, status(
                TimeZoneProviderStatus.DEPENDENCY_STATUS_OK,
                TimeZoneProviderStatus.OPERATION_STATUS_OK));
        Log.i(TAG, "时区建议 " + zoneId + "，位置 "
                + location.getLatitude() + "," + location.getLongitude());
    }

    private static TimeZoneProviderStatus status(int locationStatus, int operationStatus) {
        return new TimeZoneProviderStatus.Builder()
                .setLocationDetectionDependencyStatus(locationStatus)
                .setConnectivityDependencyStatus(
                        TimeZoneProviderStatus.DEPENDENCY_STATUS_NOT_APPLICABLE)
                .setTimeZoneResolutionOperationStatus(operationStatus)
                .build();
    }
}
