/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

package io.github.lumaparallax.vsouchi.v4l2;

import android.content.Context;
import android.graphics.ImageFormat;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.os.Build;
import android.util.Size;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import io.github.lumaparallax.vsouchi.Logger;

public class CameraHardwareManager {
    private static final String TAG = "vSouchi:V4L2";
    private static final int MAX_REGISTERED_CAMERAS = 16;
    private final Context context;
    private final V4l2Bridge bridge;
    private final CameraEngine cameraEngine;

    public CameraHardwareManager(Context context, V4l2Bridge bridge, CameraEngine cameraEngine) {
        this.context = context;
        this.bridge = bridge;
        this.cameraEngine = cameraEngine;
    }

    public CameraHardwareManager(Context context, V4l2Bridge bridge) {
        this(context, bridge, null);
    }

    private String resolveCameraRole(CameraCharacteristics chars, Integer facing) {
        if (facing != null && facing == CameraCharacteristics.LENS_FACING_FRONT) return "Front Selfie";
        if (facing != null && facing == CameraCharacteristics.LENS_FACING_EXTERNAL) return "External";

        float[] focalLengths = chars.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS);
        android.util.SizeF sensorSize = chars.get(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE);
        if (focalLengths != null && focalLengths.length > 0 && sensorSize != null
                && sensorSize.getWidth() > 0 && focalLengths[0] > 0) {
            double hFov = 2.0 * Math.toDegrees(Math.atan(sensorSize.getWidth() / (2.0 * focalLengths[0])));
            if (hFov >= 85.0) return "Rear Ultra-Wide";
            if (hFov <= 45.0) return "Rear Telephoto";
        }
        return "Rear Main";
    }

    private int[] extractAeFpsTargets(CameraCharacteristics chars) {
        android.util.Range<Integer>[] ranges = chars.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
        java.util.Set<Integer> fpsSet = new java.util.TreeSet<>(Collections.reverseOrder());
        if (ranges != null) {
            for (android.util.Range<Integer> r : ranges) {
                if (r.getUpper() >= 5) fpsSet.add(r.getUpper());
                if (r.getLower() >= 10) fpsSet.add(r.getLower());
            }
        }
        if (fpsSet.isEmpty()) fpsSet.add(30);
        int[] result = new int[fpsSet.size()];
        int idx = 0;
        for (int f : fpsSet) result[idx++] = f;
        return result;
    }

    private boolean registerCamera(CameraCharacteristics chars, String logicalCameraId,
                                   String physicalCameraId, int index, String brand) {
        try {
            Integer facing = chars.get(CameraCharacteristics.LENS_FACING);
            String role = resolveCameraRole(chars, facing);
            int megapixels = 0;
            Size pixelArray = chars.get(CameraCharacteristics.SENSOR_INFO_PIXEL_ARRAY_SIZE);
            if (pixelArray != null) {
                megapixels = (int) Math.round((pixelArray.getWidth() * (double) pixelArray.getHeight()) / 1_000_000.0);
            }

            String deviceName = brand + " " + role + (megapixels > 0 ? " (" + megapixels + "MP)" : "");
            if (physicalCameraId != null && !physicalCameraId.isEmpty()) {
                deviceName += " [Physical]";
            }
            if (deviceName.length() > 31) deviceName = deviceName.substring(0, 31);

            StreamConfigurationMap map = chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
            if (map == null) return false;
            int[] rawFormats = map.getOutputFormats();
            if (rawFormats == null || rawFormats.length == 0) return false;

            boolean hasYuv = false, hasJpeg = false, hasRaw = false;
            for (int fmt : rawFormats) {
                if (fmt == ImageFormat.YUV_420_888) hasYuv = true;
                else if (fmt == ImageFormat.JPEG) hasJpeg = true;
                else if (fmt == ImageFormat.RAW_SENSOR) hasRaw = true;
            }
            int supportedCount = (hasYuv ? 1 : 0) + (hasJpeg ? 1 : 0) + (hasRaw ? 1 : 0);
            if (supportedCount == 0) return false;

            int[] formats = new int[supportedCount];
            int fmtIdx = 0;
            if (hasYuv) formats[fmtIdx++] = ImageFormat.YUV_420_888;
            if (hasJpeg) formats[fmtIdx++] = ImageFormat.JPEG;
            if (hasRaw) formats[fmtIdx++] = ImageFormat.RAW_SENSOR;

            Integer cfa = chars.get(CameraCharacteristics.SENSOR_INFO_COLOR_FILTER_ARRANGEMENT);
            int cfaVal = (cfa != null) ? cfa : 0;
            int totalResCount = 0;
            for (int fmt : formats) {
                Size[] sizes = map.getOutputSizes(fmt);
                if (sizes != null) totalResCount += sizes.length;
            }
            if (totalResCount == 0) return false;

            int[] resFmts = new int[totalResCount];
            int[] resWs = new int[totalResCount];
            int[] resHs = new int[totalResCount];
            int[] resFps = new int[totalResCount];
            int idx = 0;
            for (int fmt : formats) {
                Size[] sizes = map.getOutputSizes(fmt);
                if (sizes == null) continue;
                for (Size size : sizes) {
                    resFmts[idx] = fmt;
                    resWs[idx] = size.getWidth();
                    resHs[idx] = size.getHeight();
                    long minDuration = map.getOutputMinFrameDuration(fmt, size);
                    long stallDuration = map.getOutputStallDuration(fmt, size);
                    long totalDuration = minDuration + stallDuration;
                    resFps[idx] = totalDuration > 0
                            ? (int) Math.max(1, Math.round(1_000_000_000.0 / totalDuration)) : 30;
                    idx++;
                }
            }

            Float minFocus = chars.get(CameraCharacteristics.LENS_INFO_MINIMUM_FOCUS_DISTANCE);
            boolean hasFocus = minFocus != null && minFocus > 0.0f;
            float focusMax = hasFocus ? minFocus : 0.0f;
            android.util.Range<Long> exposureRange = chars.get(CameraCharacteristics.SENSOR_INFO_EXPOSURE_TIME_RANGE);
            boolean hasExposure = exposureRange != null;
            long minExposure = hasExposure ? exposureRange.getLower() : 0;
            long maxExposure = hasExposure ? exposureRange.getUpper() : 0;
            Integer sensorOrientation = chars.get(CameraCharacteristics.SENSOR_ORIENTATION);
            int orientation = sensorOrientation != null ? sensorOrientation : 0;
            int hflip = facing != null && facing == CameraCharacteristics.LENS_FACING_FRONT ? 1 : 0;

            bridge.nativeAddCamera(index, deviceName, logicalCameraId, formats, resFmts, resWs, resHs, resFps,
                    extractAeFpsTargets(chars), cfaVal, hasFocus, focusMax, hasExposure,
                    minExposure, maxExposure, orientation, hflip);
            Logger.i(TAG, "Registered camera input [" + index + "]: " + deviceName
                    + " (logical=" + logicalCameraId + ", physical="
                    + (physicalCameraId == null ? "" : physicalCameraId) + ")");
            return true;
        } catch (Exception e) {
            Logger.e(TAG, "Could not register camera route " + logicalCameraId + "/" + physicalCameraId, e);
            return false;
        }
    }

    public void probeAndPushCapabilities() {
        try {
            CameraManager manager = (CameraManager) context.getSystemService(Context.CAMERA_SERVICE);
            String[] cameraIds = manager.getCameraIdList();
            bridge.nativeClearCameras();

            List<String> logicalRoutes = new ArrayList<>();
            List<String> physicalRoutes = new ArrayList<>();
            String rawMfr = Build.MANUFACTURER;
            String brand = rawMfr != null && !rawMfr.isEmpty()
                    ? rawMfr.substring(0, 1).toUpperCase() + rawMfr.substring(1) : "Android";

            for (String cameraId : cameraIds) {
                if (logicalRoutes.size() >= MAX_REGISTERED_CAMERAS) break;
                CameraCharacteristics logicalChars = manager.getCameraCharacteristics(cameraId);
                List<String> physicalIds = new ArrayList<>();
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                    int[] capabilities = logicalChars.get(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES);
                    boolean isLogicalMultiCamera = false;
                    if (capabilities != null) {
                        for (int capability : capabilities) {
                            if (capability == CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES_LOGICAL_MULTI_CAMERA) {
                                isLogicalMultiCamera = true;
                                break;
                            }
                        }
                    }
                    if (isLogicalMultiCamera) {
                        physicalIds.addAll(logicalChars.getPhysicalCameraIds());
                    }
                }

                // Prefer separately routable physical lenses over the aggregate logical node.
                boolean registeredPhysical = false;
                for (String physicalId : physicalIds) {
                    if (logicalRoutes.size() >= MAX_REGISTERED_CAMERAS) break;
                    if (Build.VERSION.SDK_INT < Build.VERSION_CODES.P) break;
                    // CameraManager exposes physical characteristics from API 29. On API 28,
                    // physical IDs are also standalone IDs and can be queried through it.
                    try {
                        CameraCharacteristics physicalChars = manager.getCameraCharacteristics(physicalId);
                        int nextIndex = logicalRoutes.size();
                        if (registerCamera(physicalChars, cameraId, physicalId, nextIndex, brand)) {
                            logicalRoutes.add(cameraId);
                            physicalRoutes.add(physicalId);
                            registeredPhysical = true;
                        }
                    } catch (Exception physicalError) {
                        Logger.w(TAG, "Skipping inaccessible physical camera " + physicalId, physicalError);
                    }
                }

                // If no physical output can be registered, retain the normal logical camera.
                if (!registeredPhysical && logicalRoutes.size() < MAX_REGISTERED_CAMERAS) {
                    int nextIndex = logicalRoutes.size();
                    if (registerCamera(logicalChars, cameraId, "", nextIndex, brand)) {
                        logicalRoutes.add(cameraId);
                        physicalRoutes.add("");
                    }
                }
            }

            if (cameraEngine != null) {
                cameraEngine.setAvailableCameraRoutes(
                        logicalRoutes.toArray(new String[0]),
                        physicalRoutes.toArray(new String[0]));
            }
            Logger.i(TAG, "Camera discovery complete: " + logicalRoutes.size() + " usable V4L2 inputs");
        } catch (Exception e) {
            Logger.e(TAG, "Failed to probe camera capabilities", e);
        }
    }
}