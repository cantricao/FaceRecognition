#pragma once

#include <android/log.h>

#define VV_LOG_TAG "VulkanVision"
#define VV_LOGI(...) __android_log_print(ANDROID_LOG_INFO, VV_LOG_TAG, __VA_ARGS__)
#define VV_LOGW(...) __android_log_print(ANDROID_LOG_WARN, VV_LOG_TAG, __VA_ARGS__)
#define VV_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, VV_LOG_TAG, __VA_ARGS__)
