# Multi-camera and camera controls

## Current implementation

vSouchi currently exposes one virtual V4L2 capture node. Android camera IDs discovered by
`CameraManager.getCameraIdList()` are registered as V4L2 inputs. Applications enumerate
them with `VIDIOC_ENUMINPUT`, read the active input with `VIDIOC_G_INPUT`, and select an
input with `VIDIOC_S_INPUT`. The bridge switches the active Camera2 device before the next
stream starts.

This is input selection on one `/dev/video0`; it is not yet one Linux device node per lens.
The current discovery loop only enumerates top-level Camera2 IDs. Physical camera IDs
belonging to a logical multi-camera are not registered independently.

## Goals

- Preserve the existing `/dev/video0` path and Chromium-compatible open/enumeration behavior.
- Keep the existing V4L2 input-selection ABI working.
- Discover logical cameras and, where Camera2 permits it, their physical camera IDs.
- Give every selectable input a stable, unique name and stable mapping to its Camera2 ID.
- Never advertise a lens that cannot actually be opened/routed by the current Android device.
- Add camera controls only when the selected camera reports the corresponding capability.
- Keep unsupported controls absent rather than returning fake success.

## Camera discovery and selection

1. Build a camera registry from Camera2 characteristics. Keep each entry's logical camera ID
   separate from its optional physical camera ID.
2. Register only entries with supported output formats and sizes; assign compact V4L2 input
   indices after filtering so unsupported camera IDs cannot leave empty input slots.
3. On API 28+, inspect `LOGICAL_MULTI_CAMERA` and `getPhysicalCameraIds()`; obtain each
   physical camera's characteristics and supported output sizes. The current branch registers
   usable physical routes and retains the aggregate logical camera only when no physical route
   could be registered.
4. Resolve display labels using facing, focal length, sensor size, and physical ID. Do not
   infer that a device has an ultra-wide or telephoto lens from ID ordering.
5. Open the logical parent Camera2 ID. For a physical route, use
   `OutputConfiguration.setPhysicalCameraId()` through a `SessionConfiguration` so frames
   are routed from the requested physical lens rather than the logical aggregate.
6. On `VIDIOC_S_INPUT`, tear down the previous session and select the matching logical /
   physical route. Keep one node as the compatibility default. Separate `/dev/videoN` nodes
   remain a distinct future architecture change requiring per-node broker state, buffers,
   and enumeration.

## Camera controls

The control registry must be per-camera and capability-driven. Probe Camera2 characteristics
for flash availability, digital zoom range, AE compensation range/step, exposure-time and ISO
ranges, focus distance, and available AWB modes.

Initial mappings:

- Torch: V4L2 flash LED mode to Camera2 `FLASH_MODE_TORCH`, only if flash is available.
- Zoom: V4L2 absolute zoom to `SCALER_CROP_REGION`, clamped to the camera's maximum zoom.
- Auto brightness: exposure compensation to `CONTROL_AE_EXPOSURE_COMPENSATION`, using the
  reported compensation range and step. This is not the same as pixel brightness processing.
- Manual exposure: exposure time and ISO must both be clamped to sensor ranges; do not use a
  fixed ISO for every device.
- White balance: auto mode to supported `CONTROL_AWB_MODE`; manual temperature only where
  Camera2 manual color correction is supported.
- Focus: retain existing auto/manual behavior, clamped to the selected camera's focus range.

Control query, get, and set paths must all agree on the selected camera's capabilities and
current values. A control that is unsupported for the selected camera must report unavailable.

## Compatibility and acceptance criteria

- Existing FFmpeg, v4l2-ctl, Firefox, and Chromium camera access on `/dev/video0` remains intact.
- `VIDIOC_ENUMINPUT` lists only usable inputs with non-empty unique names.
- `VIDIOC_G_INPUT` and `VIDIOC_S_INPUT` round-trip the selected input correctly.
- Switching inputs never reuses a stale Camera2 session or ImageReader surface.
- Every advertised control has valid per-camera range, default, get, and set behavior.
- Camera2 errors (permission denial, unavailable camera, unsupported physical routing) fail
  cleanly without crashing the bridge.
- ABI builds and CI pass before a feature PR is marked ready.
