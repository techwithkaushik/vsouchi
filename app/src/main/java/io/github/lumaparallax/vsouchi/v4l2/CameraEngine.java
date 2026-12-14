/*
 * Copyright (C) 2026 Luma Parallax
 * SPDX-License-Identifier: GPL-3.0-only
 */

package io.github.lumaparallax.vsouchi.v4l2;

import android.annotation.SuppressLint;
import android.content.Context;
import android.graphics.ImageFormat;
import android.hardware.camera2.*;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Range;
import android.view.Surface;
import java.util.Arrays;
import java.util.Collections;
import io.github.lumaparallax.vsouchi.Logger;

public class CameraEngine {
    private static final String TAG = "vSouchi:Camera";
    private final Context context;
    private final V4l2Bridge bridge;
    private final CaptureSessionController sessionController;

    private CameraDevice cameraDevice;
    private CameraCaptureSession captureSession;
    private Surface activeSurface;

    private HandlerThread backgroundThread;
    private Handler backgroundHandler;

    private volatile boolean isStreaming = false;
    private volatile boolean isCameraBooting = false;
    private int activeWidth = 0;
    private int activeHeight = 0;
    private int activeFps = 30;
    private int activeFormat = ImageFormat.YUV_420_888;
    private int targetCameraIndex = 0;
    private volatile String[] availableCameraIds = new String[0];
    private volatile String[] availablePhysicalCameraIds = new String[0];
    private String activePhysicalCameraId = "";
    private long cameraGeneration = 0;
    private long sessionGenerationCounter = 0;

    public CameraEngine(Context context, V4l2Bridge bridge) {
        this.context = context;
        this.bridge = bridge;
        this.sessionController = new CaptureSessionController();
    }

    public void setMaxFocusDiopters(float maxDiopters) {
        sessionController.setMaxFocusDiopters(maxDiopters);
    }

    public synchronized void setAvailableCameraIds(String[] cameraIds) {
        setAvailableCameraRoutes(cameraIds, null);
    }

    /**
     * Registers logical Camera2 IDs and optional physical IDs in the same order as V4L2 inputs.
     * A physical ID is opened through its logical parent and routed at the output surface.
     */
    public synchronized void setAvailableCameraRoutes(String[] logicalIds, String[] physicalIds) {
        availableCameraIds = (logicalIds != null) ? logicalIds.clone() : new String[0];
        availablePhysicalCameraIds = (physicalIds != null) ? physicalIds.clone() : new String[0];
        if (targetCameraIndex >= availableCameraIds.length) {
            targetCameraIndex = 0;
        }
    }

    public synchronized void switchCamera(int index) {
        if (targetCameraIndex == index) return;
        if (index < 0 || index >= availableCameraIds.length) {
            Logger.e(TAG, "Ignoring invalid camera input index: " + index, null);
            return;
        }
        targetCameraIndex = index;
        cameraGeneration++;
        sessionGenerationCounter++;
        activePhysicalCameraId = (index < availablePhysicalCameraIds.length)
                ? availablePhysicalCameraIds[index] : "";

        /* Enforce sequential teardown before booting the next lens to avoid ISP lockups */
        if (captureSession != null) {
            try { captureSession.stopRepeating(); captureSession.abortCaptures(); } catch (Exception ignored) {}
            try { captureSession.close(); } catch (Exception ignored) {}
            captureSession = null;
        }
        if (cameraDevice != null) {
            cameraDevice.close();
            cameraDevice = null;
        }

        bridge.nativeDestroyImageReader();
        activeSurface = null;
        activeWidth = 0;
        activeHeight = 0;
        isCameraBooting = false;
    }

    @SuppressLint("MissingPermission")
    public synchronized void start(int width, int height, int fps, int format) {
        if (isStreaming && width == activeWidth && height == activeHeight && fps == activeFps && format == activeFormat) return;
        /*
         * Mark the new stream request active before configuring the reader/session.
         * Camera2 callbacks run asynchronously and may arrive before start() returns.
         * Setting this only at the end can make onConfigured() discard a valid
         * session, especially after a resolution/format change or while opening.
         */
        isStreaming = true;
        activeFps = fps;

        if (backgroundThread == null) {
            backgroundThread = new HandlerThread("CameraThread");
            backgroundThread.start();
            backgroundHandler = new Handler(backgroundThread.getLooper());
        }

        boolean needsNewReader = (activeSurface == null || width != activeWidth || height != activeHeight || format != activeFormat);

        int template = (format == ImageFormat.RAW_SENSOR)
                ? CameraDevice.TEMPLATE_STILL_CAPTURE
                : CameraDevice.TEMPLATE_RECORD;
        sessionController.setTemplateType(template);

        if (needsNewReader) {
            /*
             * Tear down the old Camera2 session before releasing its Surface.
             * Releasing an ImageReader while a repeating request still targets
             * its Surface can leave the camera device in an error/stalled state.
             */
            if (captureSession != null) {
                try {
                    captureSession.stopRepeating();
                    captureSession.abortCaptures();
                    captureSession.close();
                } catch (Exception ignored) {}
                captureSession = null;
            }
            bridge.nativeDestroyImageReader();
            activeSurface = bridge.nativeCreateImageReader(width, height, format, 4);

            if (activeSurface == null) {
                isStreaming = false;
                Logger.e(TAG, "FATAL: C-Bridge failed to allocate NDK ImageReader!", null);
                return;
            }

            activeWidth = width;
            activeHeight = height;
            activeFps = fps;
            activeFormat = format;

            if (cameraDevice != null) {
                createSession();
            }

        } else if (cameraDevice != null && captureSession != null) {
            activeFps = fps;
            sessionController.updateRepeatingRequest(cameraDevice, activeSurface, activeFps, captureSession, backgroundHandler);
        }

        if (cameraDevice == null) {
            /*
             * A second STREAMON can arrive while Camera2 is still opening.
             * Keep the request active; onOpened() will configure the latest
             * reader/surface instead of closing the camera as a stale request.
             */
            if (isCameraBooting) return;
            isCameraBooting = true;
            try {
                CameraManager manager = (CameraManager) context.getSystemService(Context.CAMERA_SERVICE);
                String[] ids = availableCameraIds;
                if (ids.length == 0) ids = manager.getCameraIdList();
                if (ids.length == 0) throw new IllegalStateException("No usable Camera2 devices found");
                String cid = (targetCameraIndex >= 0 && targetCameraIndex < ids.length)
                        ? ids[targetCameraIndex]
                        : ids[0];
                final String physicalId = (targetCameraIndex >= 0
                        && targetCameraIndex < availablePhysicalCameraIds.length)
                        ? availablePhysicalCameraIds[targetCameraIndex] : "";
                activePhysicalCameraId = physicalId;
                final long openGeneration = cameraGeneration;

                try {
                    // Query the selected physical lens where supported, not only its logical parent.
                    String characteristicsId = !physicalId.isEmpty() ? physicalId : cid;
                    CameraCharacteristics chars = manager.getCameraCharacteristics(characteristicsId);
                    Float minFocus = chars.get(CameraCharacteristics.LENS_INFO_MINIMUM_FOCUS_DISTANCE);
                    setMaxFocusDiopters(minFocus != null ? minFocus : 0.0f);

                    Range<Integer>[] ranges = chars.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
                    sessionController.setAvailableFpsRanges(ranges);
                    sessionController.setSensorExposureRange(
                            chars.get(CameraCharacteristics.SENSOR_INFO_EXPOSURE_TIME_RANGE));
                    sessionController.setSensorSensitivityRange(
                            chars.get(CameraCharacteristics.SENSOR_INFO_SENSITIVITY_RANGE));
                } catch (Exception capabilityError) {
                    // Keep safe defaults if a vendor cannot expose physical-lens characteristics.
                    setMaxFocusDiopters(0.0f);
                    sessionController.setSensorExposureRange(null);
                    sessionController.setSensorSensitivityRange(null);
                    Logger.e(TAG, "Could not read selected camera controls; using safe defaults", capabilityError);
                }

                manager.openCamera(cid, new CameraDevice.StateCallback() {
                    @Override
                    public void onOpened(CameraDevice camera) {
                        synchronized (CameraEngine.this) {
                            if (openGeneration != cameraGeneration || !isStreaming) {
                                camera.close();
                                return;
                            }
                            isCameraBooting = false;
                            cameraDevice = camera;
                            createSession();
                        }
                    }
                    @Override public void onDisconnected(CameraDevice c) {
                        synchronized (CameraEngine.this) {
                            c.close();
                            if (openGeneration != cameraGeneration) return;
                            isCameraBooting = false;
                            isStreaming = false;
                            captureSession = null;
                            if (cameraDevice == c) cameraDevice = null;
                            Logger.e(TAG, "Camera disconnected during streaming", null);
                        }
                    }
                    @Override public void onError(CameraDevice c, int e) {
                        synchronized (CameraEngine.this) {
                            c.close();
                            if (openGeneration != cameraGeneration) return;
                            isCameraBooting = false;
                            isStreaming = false;
                            captureSession = null;
                            if (cameraDevice == c) cameraDevice = null;
                            Logger.e(TAG, "Camera2 device error: " + e, null);
                        }
                    }
                }, backgroundHandler);
            } catch (Exception e) {
                isCameraBooting = false;
                isStreaming = false;
                Logger.e(TAG, "Failed to open camera for streaming", e);
            }
        }
    }

    private synchronized void createSession() {
        if (activeSurface == null || cameraDevice == null) return;

        try {
            final CameraDevice sessionDevice = cameraDevice;
            final long sessionGeneration = ++sessionGenerationCounter;
            final long cameraToken = cameraGeneration;
            CameraCaptureSession.StateCallback callback = new CameraCaptureSession.StateCallback() {
                @Override
                public void onConfigured(CameraCaptureSession session) {
                    synchronized (CameraEngine.this) {
                        /* Do not start repeating requests if stream was stopped during session creation */
                        if (!isStreaming || cameraDevice != sessionDevice
                                || sessionGeneration != sessionGenerationCounter
                                || cameraToken != cameraGeneration) {
                            session.close();
                            return;
                        }
                        captureSession = session;
                        sessionController.updateRepeatingRequest(cameraDevice, activeSurface, activeFps, captureSession, backgroundHandler);
                    }
                }
                @Override public void onConfigureFailed(CameraCaptureSession s) {
                    synchronized (CameraEngine.this) {
                        if (sessionGeneration != sessionGenerationCounter || cameraToken != cameraGeneration
                                || cameraDevice != sessionDevice) {
                            s.close();
                            return;
                        }
                        if (captureSession == s) captureSession = null;
                        isStreaming = false;
                    }
                    s.close();
                    Logger.e(TAG, "Hardware REJECTED the capture session!", null);
                }
            };

            if (activePhysicalCameraId != null && !activePhysicalCameraId.isEmpty()) {
                if (Build.VERSION.SDK_INT < Build.VERSION_CODES.P) {
                    throw new UnsupportedOperationException("Physical camera routing requires Android 9/API 28");
                }
                OutputConfiguration output = new OutputConfiguration(activeSurface);
                output.setPhysicalCameraId(activePhysicalCameraId);
                SessionConfiguration config = new SessionConfiguration(
                        SessionConfiguration.SESSION_REGULAR,
                        Collections.singletonList(output),
                        command -> backgroundHandler.post(command),
                        callback);
                cameraDevice.createCaptureSession(config);
            } else {
                cameraDevice.createCaptureSession(Arrays.asList(activeSurface), callback, backgroundHandler);
            }
        } catch (Exception e) {
            isStreaming = false;
            Logger.e(TAG, "Session creation failed", e);
        }
    }

    public synchronized void applyControl(int controlId, int value) {
        if (isStreaming) {
            sessionController.applyControl(controlId, value, cameraDevice, activeSurface, activeFps, captureSession, backgroundHandler);
        }
    }

    public synchronized void stopStream() {
        isStreaming = false;
        sessionGenerationCounter++;
        if (captureSession != null) {
            try {
                captureSession.stopRepeating();
                captureSession.abortCaptures();
            } catch (Exception ignored) {}
        }
    }

    public synchronized void destroy() {
        isStreaming = false;
        cameraGeneration++;

        if (captureSession != null) {
            try { captureSession.stopRepeating(); captureSession.abortCaptures(); } catch (Exception ignored) {}
            try { captureSession.close(); } catch (Exception ignored) {}
            captureSession = null;
        }

        if (cameraDevice != null) { cameraDevice.close(); cameraDevice = null; }

        bridge.nativeDestroyImageReader();
        activeSurface = null;

        if (backgroundThread != null) {
            backgroundThread.quitSafely();
            try { backgroundThread.join(500); } catch (Exception ignored) {}
            backgroundThread = null; backgroundHandler = null;
        }

        activeWidth = 0; activeHeight = 0; isCameraBooting = false;
    }
}
