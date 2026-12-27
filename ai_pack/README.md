# Play AI Packs — Chip-Targeted AOT Models

Hai module asset-pack (`scrfd_500m`, `mobile_face_net`) được cấu hình `deliveryType = "install-time"` và gắn `deviceTargetingConfig` tại [`app/device_targeting_configuration.xml`](../app/device_targeting_configuration.xml).

## Cách thêm model AOT cho từng con chip

Google Play tự động chọn **duy nhất** thư mục `assets/models#group_<DEVICE_GROUP>/` khớp SoC của máy để tải khi cài đặt:

```text
ai_pack/scrfd_500m/src/main/assets/
├── models#group_Qualcomm_SM8750/scrfd500m_480x640_float32.tflite   # bản AOT cho Snapdragon 8 Elite
├── models#group_Qualcomm_SM8850/scrfd500m_480x640_float32.tflite   # bản AOT cho Snapdragon 8 Elite Gen 5
├── models#group_Mediatek_MT6991/scrfd500m_480x640_float32.tflite   # bản AOT cho Dimensity 9400
├── models#group_Google_Tensor_G6/scrfd500m_480x640_float32.tflite  # bản AOT cho Tensor G6
├── models#group_Samsung_E9965/scrfd500m_480x640_float32.tflite     # bản AOT INT8 cho Exynos 2600
└── models#group_other/                                             # fallback (dùng model gốc trong app/src/main/assets)
```

- Runtime [`NpuModelSelector.kt`](../core/ml/src/main/java/com/example/detectionexample/litert/NpuModelSelector.kt) ưu tiên mở `models/<fileName>` (nếu slice tương ứng đã được Google Play cài vào máy), nếu không có sẽ tự fallback về `<fileName>` trong `app/src/main/assets/`.
- Kiểm tra trạng thái các slice AOT hoặc tạo thư mục theo `device_targeting_configuration.xml`:
  ```bash
  python3 scripts/compile_aot_ai_packs.py --check
  python3 scripts/compile_aot_ai_packs.py --scaffold
  ```
- Khi toàn bộ thiết bị Qualcomm đã có model **AOT INT8** trong `ai_pack/`, bỏ hẳn `qualcomm_runtime_htp_prepare` (`libQnnHtpPrepare.so`, **~91.6 MB** giải nén) chỉ bằng một cờ Gradle:
  ```bash
  ./gradlew -PenableHtpPrepare=false :app:bundleRelease
  ```
  (hoặc đặt `enableHtpPrepare=false` trong `gradle.properties`).

## Kiểm tra tách gói cục bộ bằng `bundletool`

```bash
./gradlew :app:bundleRelease
bundletool build-apks --bundle=app/build/outputs/bundle/release/app-release.aab \
    --output=app.apks --device-spec=device.json
```
