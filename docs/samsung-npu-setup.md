# Multi-Vendor NPU Setup (Qualcomm, MediaTek, Google Tensor, Samsung Exynos)

Dự án đã tích hợp sẵn đường chạy NPU đa hãng qua **LiteRT `2.5.0`** (`CompiledModel` + `Environment` + `AHardwareBuffer` zero-copy) với fallback an toàn `NPU → GPU → CPU`.

| Hãng / NPU | Gói đã tích hợp | JIT (on-device) | AOT | Runtime trên máy |
|---|---|---|---|---|
| **Qualcomm (QAIRT / HTP V68–V85)** | `litert-npu-runtime-qualcomm:2.5.0` + `qnn-runtime:2.53.0` | Có | Có | Đóng gói kèm (`useLegacyPackaging = true`, `ADSP_LIBRARY_PATH`) |
| **MediaTek (NeuroPilot APU)** | `litert-npu-runtime-mediatek:2.5.0` (`0.85 MB`) | Có | Có (khuyến nghị cho LLM/model lớn) | Có sẵn dưới dạng system library trên Dimensity |
| **Google Tensor (TPU)** | `litert-npu-runtime-google-tensor:2.5.0` (`1.3 MB`) | **Chưa** | Có | Có sẵn dưới dạng system library trên Pixel Tensor |
| **Samsung (Exynos AI LiteCore / ENN)** | *Chưa có Maven AAR prebuilt* | Không khuyến nghị | Có (bắt buộc theo SoC `E9955` / `E9965`, nguồn INT8) | `libenn_public_api_cpp.so` có sẵn trên máy Exynos; app cần nạp thêm `libLiteRtDispatch_Samsung.so` |

## Cách bật Samsung Exynos AI LiteCore (ENN) trong dự án này

Vì `google-ai-edge/LiteRT` v2.5.0 chưa phát hành AAR prebuilt cho Samsung (`dispatch_api_samsung_so` liên kết tĩnh trực tiếp với source LiteRT + Abseil + TensorFlow Lite), cần build `libLiteRtDispatch_Samsung.so` từ mã nguồn trên máy Linux x86_64:

### 1. Build `libLiteRtDispatch_Samsung.so` (chọn 1 trong 2 cách)

**Cách A — Bazel (tham khảo `litert/vendors/samsung/README.md`):**
```bash
git clone --branch v2.5.0 --depth 1 https://github.com/google-ai-edge/LiteRT.git
cd LiteRT
bazel build --config=android_arm64 //litert/vendors/samsung/dispatch:dispatch_api_so
# Output: bazel-bin/litert/vendors/samsung/dispatch/libLiteRtDispatch_Samsung.so
```

**Cách B — CMake:**
```bash
export ANDROID_NDK_HOME=/path/to/android-ndk
export EXYNOS_AI_LITECORE_ROOT=/path/to/exynos-ai-litecore
cd LiteRT/litert
cmake --preset android-arm64 \
    -DLITERT_ENABLE_ALL_VENDORS=OFF \
    -DLITERT_ENABLE_SAMSUNG=ON \
    -DLITECORE_HEADERS_DIR="${EXYNOS_AI_LITECORE_ROOT}/include"
cmake --build cmake_build_android_arm64 --target dispatch_api_samsung_so -j
# Output: cmake_build_android_arm64/vendors/samsung/dispatch/libLiteRtDispatch_Samsung.so
```

### 2. Chép thư viện vào Dynamic Feature module Samsung

```bash
mkdir -p litert_npu_runtime_libraries/samsung_runtime/src/main/jniLibs/arm64-v8a
cp path/to/libLiteRtDispatch_Samsung.so litert_npu_runtime_libraries/samsung_runtime/src/main/jniLibs/arm64-v8a/
```

Play Feature Delivery chỉ cài module `samsung_runtime` lên máy nhóm `Samsung_E9955` / `Samsung_E9965` (khai báo trong [`app/device_targeting_configuration.xml`](../app/device_targeting_configuration.xml)). Ở runtime, [`LiteRtEnvironment.kt`](../core/ml/src/main/java/com/example/detectionexample/litert/LiteRtEnvironment.kt) tự kiểm tra `libLiteRtDispatch_Samsung.so` trong `nativeLibraryDir` và tự nhận diện `NpuVendor.SAMSUNG` nếu tồn tại (ngược lại sẽ ghi log và fallback GPU/CPU).

### 3. Biên dịch model AOT cho Exynos 2500 (`E9955`) / Exynos 2600 (`E9965`)

Exynos AI LiteCore yêu cầu model **INT8** biên dịch AOT trên host **Linux x86_64** (không hỗ trợ nguồn FP16):

```bash
pip install ai-edge-litert ai-edge-litert-sdk-samsung
python3 - <<'PY'
from ai_edge_litert.aot import aot_compile as aot
from ai_edge_litert.aot.vendors.samsung import target as samsung

result = aot.aot_compile(
    "model_int8.tflite",
    output_dir="compiled_models",
    target=samsung.Target(soc_model=samsung.SocModel.E9965),  # hoặc E9955
)
print(result)
PY
```

*(Tương tự, **Google Tensor** cũng cần bước AOT compile qua `ai-edge-litert` trước khi chạy thực tế trên TPU; hai model `float32` hiện có trong repo sẽ tự fallback GPU/CPU trên Tensor cho đến khi thay bằng model AOT tương ứng.)*
