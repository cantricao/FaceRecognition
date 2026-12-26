package com.example.detectionexample.telemetry

import android.content.Context
import android.os.Build
import android.os.HardwarePropertiesManager
import android.os.PowerManager
import java.io.File

/**
 * Reads live Android thermal status, headroom forecast, and skin temperature
 * without requiring special permissions.
 */
object ThermalMonitor {

    fun sample(context: Context): ThermalSnapshot {
        val powerManager = context.getSystemService(Context.POWER_SERVICE) as? PowerManager
        val statusCode = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q && powerManager != null) {
            runCatching { powerManager.currentThermalStatus }.getOrDefault(0)
        } else {
            0
        }
        val headroom = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && powerManager != null) {
            runCatching { powerManager.getThermalHeadroom(5) }.getOrDefault(Float.NaN)
        } else {
            Float.NaN
        }
        val skinTemp = readSkinTemperatureCelsius(context)
        return ThermalSnapshot(
            statusCode = statusCode,
            statusLabel = labelForStatus(statusCode),
            headroomForecast5s = headroom,
            skinTempCelsius = skinTemp,
        )
    }

    fun labelForStatus(status: Int): String = when (status) {
        PowerManager.THERMAL_STATUS_NONE -> "NONE"
        PowerManager.THERMAL_STATUS_LIGHT -> "LIGHT"
        PowerManager.THERMAL_STATUS_MODERATE -> "MODERATE"
        PowerManager.THERMAL_STATUS_SEVERE -> "SEVERE"
        PowerManager.THERMAL_STATUS_CRITICAL -> "CRITICAL"
        PowerManager.THERMAL_STATUS_EMERGENCY -> "EMERGENCY"
        PowerManager.THERMAL_STATUS_SHUTDOWN -> "SHUTDOWN"
        else -> "UNKNOWN"
    }

    private fun readSkinTemperatureCelsius(context: Context): Float? {
        val hpmTemp = runCatching {
            val hpm = context.getSystemService(Context.HARDWARE_PROPERTIES_SERVICE) as? HardwarePropertiesManager
            val temps = hpm?.getDeviceTemperatures(
                HardwarePropertiesManager.DEVICE_TEMPERATURE_SKIN,
                HardwarePropertiesManager.TEMPERATURE_CURRENT
            )
            temps?.firstOrNull()?.takeIf { it > -100f }
        }.getOrNull()
        if (hpmTemp != null) return hpmTemp
        return runCatching {
            File("/sys/class/thermal").listFiles()
                ?.filter { it.name.startsWith("thermal_zone") }
                ?.firstNotNullOfOrNull { zone ->
                    val type = File(zone, "type").takeIf(File::canRead)?.readText()?.trim().orEmpty()
                    if (type.contains("skin", ignoreCase = true) || type.contains("xo", ignoreCase = true)) {
                        val raw = File(zone, "temp").takeIf(File::canRead)?.readText()?.trim()?.toFloatOrNull()
                        if (raw != null && raw > 0f) {
                            if (raw > 1000f) raw / 1000f else raw
                        } else {
                            null
                        }
                    } else {
                        null
                    }
                }
        }.getOrNull()
    }
}
