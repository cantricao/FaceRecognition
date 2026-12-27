<p align="center">
  <img src="screenshots/export/feature_graphic.png" alt="FaceRecognition Feature Graphic" width="100%" />
</p>

# FaceRecognition ⚡
### Zero-Copy Vulkan 1.3, Multi-Vendor NPU (LiteRT 2.5) & AR Vision Platform for Android

[![Android CI](https://github.com/cantricao/FaceRecognition/actions/workflows/ci.yml/badge.svg)](https://github.com/cantricao/FaceRecognition/actions/workflows/ci.yml)
[![Kotlin](https://img.shields.io/badge/Kotlin-2.5.0-7F52FF.svg?logo=kotlin&logoColor=white)](https://kotlinlang.org)
[![C++20 / NDK](https://img.shields.io/badge/C%2B%2B20-NDK%20r30%20(16KB)-00599C.svg?logo=cplusplus&logoColor=white)](https://developer.android.com/ndk)
[![Vulkan](https://img.shields.io/badge/Vulkan-1.3%20Compute%20%2B%20PBR-AC162C.svg?logo=vulkan&logoColor=white)](https://www.vulkan.org)
[![Android Gradle Plugin](https://img.shields.io/badge/AGP-9.5.3-3DDC84.svg?logo=android&logoColor=white)](https://developer.android.com/studio/releases/gradle-plugin)
[![Gradle](https://img.shields.io/badge/Gradle-9.9.4-02303A.svg?logo=gradle&logoColor=white)](https://gradle.org)
[![Compile SDK](https://img.shields.io/badge/Compile%20SDK-37-3DDC84.svg)](https://developer.android.com)
[![LiteRT](https://img.shields.io/badge/Google%20LiteRT-2.5.0-FF6F00.svg)](https://ai.google.dev/edge/litert)
[![Jetpack Compose](https://img.shields.io/badge/Compose-Material%203%20%7C%20Nav3%20%7C%20Ink-4285F4.svg?logo=jetpackcompose&logoColor=white)](https://developer.android.com/jetpack/compose)
[![Media3](https://img.shields.io/badge/Media3-1.11.2-0F9D58.svg)](https://developer.android.com/media/media3)
[![License](https://img.shields.io/badge/License-Apache%202.0-blue.svg)](https://www.apache.org/licenses/LICENSE-2.0)

---

## 📸 App Store & Google Play Experience

Designed around Google Play Multi-Device and Material 3 Expressive guidelines, **FaceRecognition** combines a hardware-accelerated Vulkan 1.3 camera/video pipeline with adaptive Jetpack Compose layouts across phones, foldables, tablets, Wear OS, Android TV, Android Automotive OS, and Android XR smart glasses.

<p align="center">
  <img src="screenshots/export/full_set_preview.png" alt="FaceRecognition Store Screenshots Showcase" width="100%" />
</p>

<div align="center">

| 01 · Instant Face Recognition | 02 · Built for Every Screen | 03 · 100% Private. Zero Cloud. |
| :---: | :---: | :---: |
| <img src="screenshots/export/google-play-phone/01.png" width="280" /> | <img src="screenshots/export/google-play-phone/02.png" width="280" /> | <img src="screenshots/export/google-play-phone/03.png" width="280" /> |
| **Zero-Copy Vulkan 1.3 + NPU ML**<br/>Live CameraX `AHardwareBuffer` HUD, Detect-then-Track optical flow, and AR Ink face paint. | **Adaptive Across Form Factors**<br/>Navigation 3 multi-backstack UI for phones, foldables, tablets, TV, Wear OS, Auto & XR. | **Biometric Isolation at Rest**<br/>Local Room 3 + Jetpack AppSearch vector index with zero raw biometric uploads. |

| 04 · Media3 Vulkan Video AI | 05 · Glanceable on Wear OS | 06 · Pro-Grade Precision |
| :---: | :---: | :---: |
| <img src="screenshots/export/google-play-phone/04.png" width="280" /> | <img src="screenshots/export/google-play-phone/05.png" width="280" /> | <img src="screenshots/export/google-play-phone/06.png" width="280" /> |
| **Media3 + Vulkan `ImageReader`**<br/>Hardware `MediaCodec` decode into zero-copy Vulkan face detection, tone-mapping & Cast. | **Wear OS Companion Sync**<br/>Active identity counters, rotary crown scrolling, and Glance Wear widgets. | **Per-Stage GPU/NPU Telemetry**<br/>Live `VkQueryPool` GPU timestamps, thermal headroom advisor, and multi-backend switching. |

</div>

> [!TIP]
> Explore the store asset suite in [`screenshots/full_set.html`](screenshots/full_set.html) and pre-rendered exports in [`screenshots/export/`](screenshots/export/).

---

## 📑 Table of Contents

- [Overview & Key Capabilities](#-overview--key-capabilities)
- [Zero-Copy Vulkan 1.3 & Multi-Vendor NPU Pipeline](#-zero-copy-vulkan-13--multi-vendor-npu-pipeline)
  - [End-to-End Hardware Dataflow](#end-to-end-hardware-dataflow)
  - [Multi-Vendor NPU & Accelerator Hierarchy](#multi-vendor-npu--accelerator-hierarchy)
  - [Vision Models, Trackers & Shaders](#vision-models-trackers--shaders)
  - [AR 3D Face Painting (Jetpack Ink + MediaPipe + Vulkan PBR)](#ar-3d-face-painting-jetpack-ink--mediapipe--vulkan-pbr)
  - [Media3 ExoPlayer ↔ Vulkan Integration](#media3-exoplayer--vulkan-integration)
- [Chip-Targeted Delivery (Play Feature Delivery & Play AI Packs)](#-chip-targeted-delivery-play-feature-delivery--play-ai-packs)
- [Modular Clean Architecture](#-modular-clean-architecture)
- [Data, On-Device GenAI & Assistant Ecosystem](#-data-on-device-genai--assistant-ecosystem)
- [Multi-Platform & Adaptive Form Factors](#-multi-platform--adaptive-form-factors)
- [Security, Privacy & 16 KB Page Compliance](#-security-privacy--16-kb-page-compliance)
- [Continuous Integration & Testing](#-continuous-integration--testing)
- [Getting Started](#-getting-started)
- [Documentation Index](#-documentation-index)
- [License](#-license)

---

## 📌 Overview & Key Capabilities

**FaceRecognition** is an Android computer-vision reference platform built around an end-to-end **C++20 / Vulkan 1.3 / `AHardwareBuffer` zero-copy pipeline** and **Google LiteRT `2.5.0` (`CompiledModel`)**. Camera and video frames stay in hardware buffers from sensor/decoder acquisition through preprocessing, NPU/GPU inference, optical-flow tracking, PBR 3D face-mesh compositing, and `VkSwapchainKHR` display presentation.

### Highlights
- **Pure Vulkan 1.3 Camera & Video Engine (Zero OpenGL ES)**:
  - External `YUV_420_888` / `PRIVATE` `AHardwareBuffer` sampling via immutable `VkSamplerYcbcrConversion`.
  - Fused single-pass compute shader (`preprocess_external_yuv_to_tensor.comp`) performing mirror, rotation (`0°/90°/180°/270°`), crop, bilinear resize, and `FP32` / packed `UINT8` / packed `INT8` tensor output without requiring `VK_KHR_8bit_storage` or an intermediate RGBA buffer.
  - Synchronization handoff to LiteRT `LiteRtCreateTensorBufferFromAhwb` via native sync fence file descriptors.
- **Hybrid Detect-then-Track Loop**:
  - Runs full SCRFD detection on key intervals or confidence drop, while intermediate frames run a **3-slot async fence ring-buffer Vulkan 1.3 compute pyramidal Lucas–Kanade + NCC tracker** (`VulkanComputeTracker`) that writes directly into the GPU overlay SSBO bound by `VulkanCameraRenderer` (zero `AHardwareBuffer_lock`, zero 4 KB CPU copy), plus a portable **C++20 Clang vector-extension SIMD** tracker (`HybridFaceTracker`).
- **Multi-Vendor NPU Acceleration with Chip-Targeted Delivery**:
  - Native **LiteRT `2.5.0`** dispatch across **Qualcomm Hexagon HTP** (QAIRT/QNN `2.53.0`, V68–V81), **MediaTek NeuroPilot**, **Google Tensor TPU**, and **Samsung Exynos AI LiteCore (ENN)** with automatic `NPU → Vulkan/GPU → CPU (XNNPACK)` fallback.
  - Split via **Play Feature Delivery** and **Play AI Packs** (`device_targeting_configuration.xml`) so each device downloads only its matching SoC runtime and AOT model slice.
- **AR 3D Face Painting with Jetpack Ink & Vulkan PBR**:
  - Combines **Jetpack Ink `1.1.0-alpha14`** custom textured/sparkle brushes (`androidx.input:input-motionprediction:1.0.1`), **MediaPipe Face Landmarker `1.5.0`** (468 3D surface landmarks), barycentric UV raycasting, and a **Cook–Torrance GGX + TBN normal-mapped sparkle Vulkan graphics pass** (`VulkanFaceMeshRenderer`).
- **Room 3 + Jetpack AppSearch Vector Search + On-Device GenAI**:
  - Migrated to **Room `3.0.3`** and **Jetpack AppSearch `1.1.0`** `EmbeddingProperty` similarity search, paired with **Jetpack AppFunctions `1.0.0`**, **ML Kit GenAI (Gemini Nano)**, **LiteRT-LM `0.21.0`**, and optional **Firebase AI Logic (`35.3.0`)**.
- **Stage-Level GPU/CPU Telemetry & Thermal Advisor**:
  - Hardware `VkQueryPool` GPU timestamps + CPU wall times across all 8 pipeline stages, paired with Android `PowerManager` thermal headroom monitoring (`PipelineBenchmarkAdvisor`) to recommend NPU vs. Vulkan GPU vs. CPU SIMD dynamically.

---

## ⚡ Zero-Copy Vulkan 1.3 & Multi-Vendor NPU Pipeline

### End-to-End Hardware Dataflow

```mermaid
flowchart LR
    A["CameraX ImageAnalysis / SurfaceRequest<br/>or Media3 ExoPlayer ImageReader<br/>(PRIVATE AHardwareBuffer)"] --> B{"Detect or Track Frame?"}

    B -->|"Detect Frame"| C["Vulkan 1.3 Compute<br/>preprocess_external_yuv_to_tensor.comp<br/>(YUV->RGB + Rotate + Resize + FP32/INT8/UINT8)"]
    C -->|"AHWB BLOB + Sync Fence FD"| D["LiteRT 2.5 CompiledModel<br/>or NCNN Vulkan / OpenCV 5.1"]
    D --> E["SCRFD-500M Decode +<br/>AGSL RuntimeShader Face Crop"]
    E --> F["MobileFaceNet (192-d)<br/>-> AppSearch Vector Match<br/>+ Room 3 Persistence"]

    B -->|"Intermediate Frame"| G["Vulkan 1.3 Async Ring Tracker<br/>(3-Slot Fence Pyramidal LK + NCC)<br/>Direct GPU VkBuffer Overlay SSBO"]

    F --> H["VulkanCameraRenderer<br/>camera_effect_tonemap_overlay.comp<br/>+ VulkanFaceMeshRenderer (468-vtx 3D PBR)"]
    G --> H
    H --> I["VkSwapchainKHR<br/>(CameraX SurfaceOutput /<br/>Compose AndroidExternalSurface)"]
```

### Multi-Vendor NPU & Accelerator Hierarchy

| Priority | Backend | Target Silicon | Runtime & Delivery Module |
| :---: | :--- | :--- | :--- |
| **1** | **LiteRT NPU** | Qualcomm Snapdragon (Hexagon V68–V81) | `litert:2.5.0` + `qnn-runtime:2.53.0` (`:litert_npu_runtime_libraries:qualcomm_runtime_*`) |
| **1** | **LiteRT NPU** | MediaTek Dimensity (NeuroPilot APU) | `litert-npu-runtime-mediatek:2.5.0` (`:litert_npu_runtime_libraries:mediatek_runtime_common`) |
| **1** | **LiteRT NPU** | Google Pixel (Tensor TPU) | `litert-npu-runtime-google-tensor:2.5.0` (`:litert_npu_runtime_libraries:google_tensor_runtime`, AOT) |
| **1** | **LiteRT NPU** | Samsung Exynos (ENN / AI LiteCore) | `:litert_npu_runtime_libraries:samsung_runtime` (`libLiteRtDispatch_Samsung.so`, INT8 AOT — see [`docs/samsung-npu-setup.md`](docs/samsung-npu-setup.md)) |
| **2** | **Vulkan 1.3 / GPU** | Adreno, Mali, Xclipse, Immortalis | LiteRT GPU/Vulkan delegate, NCNN Vulkan `VkImage` zero-lock detector, Vulkan 1.3 compute shaders |
| **3** | **CPU SIMD** | ARM64 (`arm64-v8a`) & `x86_64` | LiteRT XNNPACK big-core thread pool + C++20 `ext_vector_type` portable SIMD kernels |

### Vision Models, Trackers & Shaders

- **Face Detection**:
  - **SCRFD-500M (`scrfd500m_480x640_float32.tflite`)**: Primary 5-landmark face detector running through `LiteRtAhwbEngine` with automatic `FP32` / `UINT8` / `INT8` per-tensor quantization domain resolution (`[0, 1]`, `[0, 255]`, `[-1, 1]`).
  - **NCNN SCRFD-2.5G-KPS Vulkan (`NcnnVulkanAhwbDetector`)**: Direct `AHardwareBuffer` → `VkImage` zero-lock Vulkan inference path.
  - **OpenCV 5.1.0 YuNet (`face_detection_yunet_2026may.onnx`)** & **ML Kit Face Detection (`16.1.7`)**: Alternative selectable detector backends.
- **Face Alignment, Cropping & Recognition**:
  - **AGSL GPU Face Cropper (`AgslFaceCropper`)**: Hardware-accelerated `RuntimeShader` + `HardwareRenderer` cropping directly onto `HardwareBuffer`-backed bitmaps.
  - **MobileFaceNet (`mobile_face_net.tflite`)**: Extracts normalized **192-dimensional** facial embeddings matched via **Jetpack AppSearch** cosine similarity.
- **Compiled Vulkan 1.3 SPIR-V Shaders ([`core/ml/src/main/cpp/shaders/`](core/ml/src/main/cpp/shaders))**:
  - `camera_yuv_to_rgba.comp` — External YCbCr `AHardwareBuffer` → upright RGBA8 conversion.
  - `preprocess_external_yuv_to_tensor.comp` — Single-pass external YUV → rotated/resized `FP32`/`UINT8`/`INT8` NHWC tensor BLOB.
  - `preprocess_litert_blob.comp` & `preprocess_litert_blob_quant.comp` — RGBA8 → `FP32` or quantized packed 32-bit word NHWC tensor BLOB (4× lower memory bandwidth for `INT8`/`UINT8`).
  - `tracking_luma_downsample.comp` & `tracking_lk_ncc.comp` — GPU luma pyramid builder and Lucas–Kanade + Normalized Cross-Correlation tracker.
  - `camera_effect_tonemap_overlay.comp` — ACES filmic tone-mapping + anti-aliased SDF rounded bounding boxes, confidence bars, and facial landmarks.
  - `face_paint_pbr.vert` & `face_paint_pbr.frag` — 468-vertex 3D face mesh Cook–Torrance GGX PBR + TBN sparkle normal-map pass.

### AR 3D Face Painting (Jetpack Ink + MediaPipe + Vulkan PBR)

Inspired by Apple's RealityKit/PencilKit AR Face Painting workflow and built natively with Android's modern graphics stack:
- **Authoring**: **Jetpack Ink (`1.1.0-alpha14`)** `InProgressStrokes` + `CanvasStrokeRenderer` with custom textured sparkle brushes (`FacePaintBrushes`), wet-to-dry synchronization, undo/redo, segment eraser, and motion prediction.
- **3D Surface Projection**: **MediaPipe Face Landmarker (`1.5.0`)** extracts 468 3D landmarks (lazily enabled only while 3D Paint mode is active, with safe software-bitmap snapshotting off the Vulkan ring buffer). [`FaceMeshRaycaster`](core/ml/src/main/java/com/example/detectionexample/facemesh/FaceMeshRaycaster.kt) maps `FILL_CENTER` touch coordinates (with front-camera `mirrorX` awareness) onto canonical face UV coordinates (`898` triangles / `2,694` indices).
- **Rendering Modes**: Switch seamlessly between **3D PBR** (offscreen UV albedo throttled to ~60 Hz during live drag + Vulkan Cook–Torrance GGX metallic/roughness/sparkle normal map), **Floating 2D UV Pad**, **2D Face-Anchored**, and **Free Screen** modes.

### Media3 ExoPlayer ↔ Vulkan Integration

[`VulkanVideoProcessor`](feature/video/src/main/java/com/example/detectionexample/feature/video/vulkan/VulkanVideoProcessor.kt) bridges **Jetpack Media3 (`1.11.2`)** hardware decoding directly into the Vulkan engine without `AndroidView` or OpenGL ES intermediate copies:
- Redirects `ExoPlayer.setVideoSurface(...)` to an `ImageReader` (`ImageFormat.PRIVATE`, `HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE`).
- Runs `NativeVisionBridge.detectLiteRtExternalAhwb(...)` on a configurable frame cadence while rendering every video frame (with MP4 `rotationDegrees` inverse transform matrix + ACES tone-mapping + SDF face boxes) onto a Jetpack Compose `AndroidExternalSurface` (`VkSwapchainKHR`).
- Preserves default `Material3Player` controls, Android Automotive `CarAwarePlayer` driving restrictions, and automatic bypass when Google Cast (`PLAYBACK_TYPE_REMOTE`) is active.

---

## 📦 Chip-Targeted Delivery (Play Feature Delivery & Play AI Packs)

To avoid bloating installs with every vendor's NPU SDK, [`app/device_targeting_configuration.xml`](app/device_targeting_configuration.xml) partitions both native NPU dispatch libraries and AOT models by SoC group:

- **10 On-Device NPU Runtime Feature Modules** (`:litert_npu_runtime_libraries:*`):
  - `qualcomm_runtime_common`, `qualcomm_runtime_htp_prepare` *(optional)*, `qualcomm_runtime_v68`, `v69`, `v73`, `v75`, `v79`, `v81`
  - `mediatek_runtime_common`, `google_tensor_runtime`, `samsung_runtime`
- **2 Install-Time Play AI Packs** (`:ai_pack:scrfd_500m`, `:ai_pack:mobile_face_net`):
  - [`NpuModelSelector`](core/ml/src/main/java/com/example/detectionexample/litert/NpuModelSelector.kt) automatically loads SoC-compiled `models/<model>.tflite` slices when delivered by Play, falling back to `app/src/main/assets/`.
  - Check or scaffold AOT slices and omit `libQnnHtpPrepare.so` (~91.6 MB uncompressed) once Qualcomm AOT models are populated:
    ```bash
    python3 scripts/compile_aot_ai_packs.py --check
    ./gradlew -PenableHtpPrepare=false :app:bundleRelease
    ```
  - Full details: [`ai_pack/README.md`](ai_pack/README.md) and [`docs/samsung-npu-setup.md`](docs/samsung-npu-setup.md).

---

## 🏛️ Modular Clean Architecture

The project is organized into **23 Gradle modules** (11 application/core/feature modules + 10 chip-targeted NPU runtime splits + 2 Play AI Packs):

```mermaid
graph TD
    subgraph "Applications & Delivery Splits"
        APP[":app<br/>(Hilt Root, Nav3, AppFunctions, GenAI, TV, XR)"]
        WEAR[":wear<br/>(Wear OS Companion & Glance Wear)"]
        NPU_SPLITS[":litert_npu_runtime_libraries:*<br/>(Qualcomm V68-V81, MediaTek, Tensor, Samsung)"]
        AI_PACKS[":ai_pack:scrfd_500m & :ai_pack:mobile_face_net<br/>(SoC-Targeted AOT Model Packs)"]
    end

    subgraph "Feature Modules"
        F_DET[":feature:detection<br/>(CameraX Live HUD & Jetpack Ink AR Paint)"]
        F_VID[":feature:video<br/>(Media3 ExoPlayer, Cast, Auto & VulkanVideoProcessor)"]
        F_SET[":feature:settings<br/>(Identity Gallery & Engine Hyperparameters)"]
    end

    subgraph "Core Modules"
        C_CAM[":core:camera<br/>(AnalysisViewModel, Vulkan Surface/Image Effects, AGSL, Telemetry)"]
        C_ML[":core:ml<br/>(C++20 Vulkan 1.3 Engine, LiteRT 2.5, NCNN, OpenCV 5.1, MediaPipe)"]
        C_DATA[":core:data<br/>(Room 3, AppSearch Vector Store & DataStore)"]
        C_UI[":core:ui<br/>(Material 3 Expressive Tokens & Adaptive Previews)"]
        C_MODEL[":core:model<br/>(Domain Entities: Person, Recognition, FaceMeshFrame)"]
        C_COMMON[":core:common<br/>(Dispatchers, Executors & Systrace Helpers)"]
    end

    APP --> F_DET
    APP --> F_VID
    APP --> F_SET
    APP --> C_UI
    APP -.->|"Play Feature Delivery"| NPU_SPLITS
    APP -.->|"Play AI Packs"| AI_PACKS

    F_DET --> C_CAM
    F_DET --> C_ML
    F_DET --> C_DATA
    F_DET --> C_UI

    F_VID --> C_CAM
    F_VID --> C_ML
    F_VID --> C_DATA
    F_VID --> C_UI

    F_SET --> C_DATA
    F_SET --> C_UI

    C_CAM --> C_ML
    C_CAM --> C_DATA
    C_CAM --> C_MODEL
    C_CAM --> C_COMMON
    C_ML --> C_MODEL
    C_ML --> C_COMMON
    C_DATA --> C_MODEL
    C_DATA --> C_COMMON
    C_UI --> C_MODEL
```

### Core & Feature Module Reference

| Module | Role | Key Stack |
| :--- | :--- | :--- |
| [`:app`](app) | Main entry point, Hilt DI graph, Navigation 3 multi-backstack coordinator, AppFunctions, Gemini Nano / LiteRT-LM / Firebase AI Logic, Glance widgets, TV & XR activities. | Hilt `2.61`, Navigation 3 `1.2.2`, AppFunctions `1.0.0`, Firebase BOM `35.3.0` |
| [`:feature:detection`](feature/detection) | Live CameraX preview, bounding-box & telemetry HUD, and AR 3D/2D Face Painting overlay (`FacePaintOverlay`). | CameraX `1.7.0`, Jetpack Ink `1.1.0-alpha14`, Compose `1.13.1` |
| [`:feature:video`](feature/video) | Media3 video playback, `VulkanVideoProcessor` zero-copy AI effect toggle, Cast routing, and Automotive `CarAwarePlayer`. | Media3 `1.11.2`, Compose `AndroidExternalSurface`, Cast |
| [`:feature:settings`](feature/settings) | Enrolled person management, Android Photo Picker enrollment, detector/delegate/threshold configuration. | Material 3 `1.5.0`, Photo Picker |
| [`:core:camera`](core/camera) | `AnalysisViewModel`, `VulkanSurfaceProcessor`, `VulkanImageEffect`, `AgslFaceCropper`, `PipelineTelemetry`, `ThermalMonitor`. | CameraX `1.7.0`, AGSL `RuntimeShader`, Vulkan JNI |
| [`:core:ml`](core/ml) | Unified C++20/CMake native library (`libvulkan_vision_jni.so`), Vulkan 1.3 shaders, `LiteRtAhwbEngine`, `VulkanComputeTracker`, `VulkanFaceMeshRenderer`, NCNN, OpenCV 5.1, MediaPipe 468. | LiteRT `2.5.0`, QNN `2.53.0`, NDK `r30`, Vulkan `1.3`, MediaPipe `1.5.0` |
| [`:core:data`](core/data) | Room 3 relational database (`FaceRecognitionDatabase`), Jetpack AppSearch vector index (`PersonAppSearchStore`), DataStore preferences. | Room `3.0.3`, AppSearch `1.1.0`, DataStore `1.3.0` |
| [`:core:ui`](core/ui) | Material 3 design system, adaptive window-size utilities, multi-form-factor preview annotations, permission dialogs. | Material 3 `1.5.0`, Adaptive `1.3.0` |
| [`:core:model`](core/model) | Pure Kotlin domain models (`Person`, `Recognition`, `TrackedRecognition`, `FaceMeshFrame`) & serializers. | Kotlinx Serialization `1.13.0` |
| [`:core:common`](core/common) | Coroutine dispatcher qualifiers, scoped executors, and `androidx.tracing` section helpers. | Coroutines `1.11.0` |
| [`:wear`](wear) | Standalone Wear OS companion app (Min SDK `29`) with rotary crown support and Glance Wear tiles/widgets. | Wear Compose `1.7.2`, Glance Wear |

---

## 🧠 Data, On-Device GenAI & Assistant Ecosystem

- **Room 3 + Jetpack AppSearch Hybrid Persistence**:
  - Enrolled identities and metadata persist in **Room `3.0.3`** ([`FaceRecognitionDatabase`](core/data/src/main/java/com/example/detectionexample/data/local/FaceRecognitionDatabase.kt)), while 192-d face embeddings are indexed in **Jetpack AppSearch `1.1.0`** ([`PersonAppSearchStore`](core/data/src/main/java/com/example/detectionexample/data/appsearch/PersonAppSearchStore.kt)) using `EmbeddingProperty` cosine similarity search.
- **On-Device & Cloud-Optional GenAI**:
  - **Gemini Nano (`ML Kit GenAI Prompt 1.0.0` & `ML Kit Agent`)**: Local face attribute summarization and tool-calling agent workflows with Human-in-the-Loop (`HitlConfirmationTool`) confirmation.
  - **LiteRT-LM (`0.21.0`)**: Local on-device conversational assistant (`ChatViewModel`).
  - **Firebase AI Logic (`firebase-bom:35.3.0`)**: Optional cloud Gemini multimodal assistant (`FirebaseAiLogicManager`) cleanly degraded when `google-services.json` is absent.
- **Jetpack AppFunctions (`1.0.0`)**:
  - Exposes typed OS-level assistant functions (`SearchPersons`, `RegisterPerson`, `DeletePerson`) for system AI agents.

---

## 📱 Multi-Platform & Adaptive Form Factors

- **Phones, Foldables & Tablets**: Edge-to-edge Material 3 UI, `androidx.navigation3` multi-backstack state, `androidx.navigationevent` predictive back gestures, and automatic bottom-bar ↔ navigation-rail morphing.
- **Desktop / ChromeOS**: Two-pane layouts, hardware keyboard shortcuts (`Space` play/pause, `R` record), and pointer/scroll interactions.
- **Android Automotive OS**: `CarAwarePlayer` enforces `CarUxRestrictionsManager` parked-state compliance (`DD-2`, `DD-3`, `MC-1`) and `AN-1` back affordances.
- **Android TV**: Dedicated 10-foot D-pad experience (`TvActivity`) built with `androidx.tv:tv-material:1.1.0`.
- **Wear OS**: Standalone `:wear` module featuring `TransformingLazyColumn`, rotary input, and remote Glance surfaces.
- **Android XR / Display Glasses**: Projected spatial recognition HUD (`ProjectedRecognitionActivity`) built with Jetpack Compose Glimmer & Projected APIs.

---

## 🛡️ Security, Privacy & 16 KB Page Compliance

- **16 KB ELF Page Size Ready (Android 15/16+)**: Native C++20 targets (`libvulkan_vision_jni.so`, NCNN, OpenCV, LiteRT) are linked with `0x4000` (16 KB) `LOAD` segment alignment across `arm64-v8a` and `x86_64`, with release AAB packaging scoped to `arm64-v8a` where configured.
- **Zero Broad Storage Permissions**: `READ_EXTERNAL_STORAGE` / `WRITE_EXTERNAL_STORAGE` are omitted on modern Android; enrollments use the sandboxed **Android Photo Picker** (`PickMultipleVisualMedia`) and app-specific storage.
- **Credential Manager & Verified Email**: Supports Google Credential Manager (`1.6.0`) Restore Credentials and SD-JWT Verified Email parsing (`SdJwtParser`).

---

## 🧪 Continuous Integration & Testing

Every push and pull request runs a 4-job GitHub Actions pipeline ([`.github/workflows/ci.yml`](.github/workflows/ci.yml)):
1. **`Code Quality & Static Analysis`**: `detekt` with Compose rules across modules.
2. **`Screenshot Golden Tests`**: `:app:validateDebugScreenshotTest` against Compose Preview reference snapshots.
3. **`Unit Tests & Code Coverage`**: `testDebugUnitTest` (JUnit 4, Robolectric `4.18.1`, MockK, Turbine, SCRFD/Raycaster/Tracker/Vulkan matrix math tests) + aggregated `jacocoRootReport`.
4. **`Build APK & App Bundle`**: `:app:assembleDebug` and `:app:bundleRelease` verification.

### Local Verification Commands

```bash
# 1. Run static code analysis
./gradlew detekt

# 2. Run all local JVM & Robolectric unit tests
./gradlew testDebugUnitTest

# 3. Validate or update Compose Preview golden screenshots
./gradlew :app:validateDebugScreenshotTest
./gradlew :app:updateDebugScreenshotTest

# 4. Generate aggregated multi-module JaCoCo coverage report
./gradlew jacocoRootReport

# 5. Build debug APK and release App Bundle
./gradlew :app:assembleDebug :app:bundleRelease
```

---

## 🚀 Getting Started

### Prerequisites

| Requirement | Version |
| :--- | :--- |
| **JDK** | Java `17` |
| **Android SDK** | Compile SDK `37` · Target SDK `37` · Min SDK `26` (`:wear` Min SDK `29`) |
| **Android NDK & CMake** | NDK `30.0.16248370` · CMake `3.22.1+` · `glslc` (Vulkan 1.3 SPIR-V shader compilation) |
| **Build System** | Android Gradle Plugin `9.5.3` · Gradle `9.9.4` · Kotlin `2.5.0` |

> [!NOTE]
> During the first Gradle build, `:app` automatically downloads `face_landmarker.task` (MediaPipe 468 3D Face Landmarker asset, gitignored) via the `downloadFaceLandmarker` task, and `:core:ml` fetches/caches native headers & static prebuilts required by CMake. Firebase AI Logic is optional—builds succeed without `google-services.json`.

### Build & Install

```bash
# Clone the repository
git clone https://github.com/cantricao/FaceRecognition.git
cd FaceRecognition

# Assemble and install the main debug APK
./gradlew :app:assembleDebug
adb install -r app/build/outputs/apk/debug/app-debug.apk

# (Optional) Assemble and install the Wear OS companion APK
./gradlew :wear:assembleDebug
adb -s <wear-device-id> install -r wear/build/outputs/apk/debug/wear-debug.apk
```

---

## 📖 Documentation Index

- [`AGENTS.md`](AGENTS.md) — Architectural conventions, Hilt DI, Navigation 3 routing, and agent workflow rules.
- [`docs/testing.md`](docs/testing.md) — Unit, Robolectric, Compose screenshot, E2E instrumentation, and JaCoCo coverage guide.
- [`docs/samsung-npu-setup.md`](docs/samsung-npu-setup.md) — Multi-vendor NPU matrix (Qualcomm, MediaTek, Google Tensor, Samsung Exynos ENN) and AOT compilation instructions.
- [`ai_pack/README.md`](ai_pack/README.md) — Play AI Packs SoC device-targeting layout, `compile_aot_ai_packs.py`, and `bundletool` testing.
- [`screenshots/alt-text.txt`](screenshots/alt-text.txt) — Store listing accessibility alt-text copy.

---

## 📄 License

```text
Copyright 2026 FaceRecognition Project Contributors

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
```
