package com.example.detectionexample.facemesh

import com.example.detectionexample.models.FaceMeshFrame

/**
 * Result of raycasting/projecting a normalized camera-space point `(x, y)` onto the 468-vertex
 * 3D face mesh (Android counterpart to Apple's `RaycastResult` in `FacePainting/ContentView.swift`).
 */
data class FaceMeshRaycastHit(
    val u: Float,
    val v: Float,
    val depthZ: Float,
    val triangleIndex: Int,
)

/**
 * Performs barycentric ray-triangle hit testing between screen coordinates and canonical MediaPipe
 * 3D face mesh UV space (`[0, 1] x [0, 1]`, top-left origin matching Android/Vulkan textures).
 */
object FaceMeshRaycaster {

    /**
     * Maps normalized upright camera coordinates `(normX, normY)` to the closest (minimum `z`)
     * triangle UV on [mesh], returning `null` if the pointer misses the face mask.
     */
    fun normalizedToUv(
        mesh: FaceMeshFrame,
        normX: Float,
        normY: Float,
    ): FaceMeshRaycastHit? {
        if (!mesh.isValid) return null
        val lm = mesh.landmarks468
        val lmIdx = FaceMeshTopology.landmarkIndex
        val uvs = FaceMeshTopology.uvs
        val indices = FaceMeshTopology.indices

        var bestHit: FaceMeshRaycastHit? = null
        var bestZ = Float.POSITIVE_INFINITY

        for (tri in 0 until FaceMeshTopology.TRIANGLE_COUNT) {
            val base = tri * 3
            val vi0 = indices[base]
            val vi1 = indices[base + 1]
            val vi2 = indices[base + 2]

            val l0 = lmIdx[vi0] * 3
            val l1 = lmIdx[vi1] * 3
            val l2 = lmIdx[vi2] * 3

            val x0 = lm[l0]
            val y0 = lm[l0 + 1]
            val z0 = lm[l0 + 2]
            val x1 = lm[l1]
            val y1 = lm[l1 + 1]
            val z1 = lm[l1 + 2]
            val x2 = lm[l2]
            val y2 = lm[l2 + 1]
            val z2 = lm[l2 + 2]

            val denom = (y1 - y2) * (x0 - x2) + (x2 - x1) * (y0 - y2)
            if (kotlin.math.abs(denom) < EPSILON) continue

            val w0 = ((y1 - y2) * (normX - x2) + (x2 - x1) * (normY - y2)) / denom
            if (w0 < -BARY_PAD || w0 > 1f + BARY_PAD) continue
            val w1 = ((y2 - y0) * (normX - x2) + (x0 - x2) * (normY - y2)) / denom
            if (w1 < -BARY_PAD || w1 > 1f + BARY_PAD) continue
            val w2 = 1f - w0 - w1
            if (w2 < -BARY_PAD || w2 > 1f + BARY_PAD) continue

            val depth = w0 * z0 + w1 * z1 + w2 * z2
            if (depth < bestZ) {
                bestZ = depth
                val uv0 = vi0 * 2
                val uv1 = vi1 * 2
                val uv2 = vi2 * 2
                val u = (w0 * uvs[uv0] + w1 * uvs[uv1] + w2 * uvs[uv2]).coerceIn(0f, 1f)
                val v = (w0 * uvs[uv0 + 1] + w1 * uvs[uv1 + 1] + w2 * uvs[uv2 + 1]).coerceIn(0f, 1f)
                bestHit = FaceMeshRaycastHit(u = u, v = v, depthZ = depth, triangleIndex = tri)
            }
        }
        return bestHit
    }

    /**
     * Inverse mapping from canonical UV `(u, v)` back to normalized camera coordinates `(normX, normY)`.
     * Useful for projecting wet-ink previews or verifying round-trip consistency in tests.
     */
    fun uvToNormalized(
        mesh: FaceMeshFrame,
        targetU: Float,
        targetV: Float,
    ): Pair<Float, Float>? {
        if (!mesh.isValid) return null
        val lm = mesh.landmarks468
        val lmIdx = FaceMeshTopology.landmarkIndex
        val uvs = FaceMeshTopology.uvs
        val indices = FaceMeshTopology.indices

        for (tri in 0 until FaceMeshTopology.TRIANGLE_COUNT) {
            val base = tri * 3
            val vi0 = indices[base]
            val vi1 = indices[base + 1]
            val vi2 = indices[base + 2]

            val u0 = uvs[vi0 * 2]
            val v0 = uvs[vi0 * 2 + 1]
            val u1 = uvs[vi1 * 2]
            val v1 = uvs[vi1 * 2 + 1]
            val u2 = uvs[vi2 * 2]
            val v2 = uvs[vi2 * 2 + 1]

            val denom = (v1 - v2) * (u0 - u2) + (u2 - u1) * (v0 - v2)
            if (kotlin.math.abs(denom) < EPSILON) continue

            val w0 = ((v1 - v2) * (targetU - u2) + (u2 - u1) * (targetV - v2)) / denom
            if (w0 < -BARY_PAD || w0 > 1f + BARY_PAD) continue
            val w1 = ((v2 - v0) * (targetU - u2) + (u0 - u2) * (targetV - v2)) / denom
            if (w1 < -BARY_PAD || w1 > 1f + BARY_PAD) continue
            val w2 = 1f - w0 - w1
            if (w2 < -BARY_PAD || w2 > 1f + BARY_PAD) continue

            val l0 = lmIdx[vi0] * 3
            val l1 = lmIdx[vi1] * 3
            val l2 = lmIdx[vi2] * 3
            val x = w0 * lm[l0] + w1 * lm[l1] + w2 * lm[l2]
            val y = w0 * lm[l0 + 1] + w1 * lm[l1 + 1] + w2 * lm[l2 + 1]
            return x to y
        }
        return null
    }

    /**
     * Converts a view-space pixel coordinate `(sx, sy)` inside a FILL_CENTER PreviewView into
     * normalized upright camera image coordinates `[0, 1]` matching `landmarks468`.
     */
    fun viewPixelToNormalized(
        sx: Float,
        sy: Float,
        viewWidth: Float,
        viewHeight: Float,
        imageWidth: Float,
        imageHeight: Float,
        mirrorX: Boolean = false,
    ): Pair<Float, Float> {
        if (viewWidth <= 0f || viewHeight <= 0f || imageWidth <= 0f || imageHeight <= 0f) {
            return 0f to 0f
        }
        val viewAspect = viewWidth / viewHeight
        val imgAspect = imageWidth / imageHeight
        val (nxRaw, ny) = if (imgAspect > viewAspect) {
            // Image is wider than view -> cropped horizontally (FILL_CENTER).
            val visibleWidthFrac = viewAspect / imgAspect
            val cropOffset = (1f - visibleWidthFrac) * 0.5f
            (cropOffset + (sx / viewWidth) * visibleWidthFrac) to (sy / viewHeight)
        } else {
            // Image is taller than view -> cropped vertically.
            val visibleHeightFrac = imgAspect / viewAspect
            val cropOffset = (1f - visibleHeightFrac) * 0.5f
            (sx / viewWidth) to (cropOffset + (sy / viewHeight) * visibleHeightFrac)
        }
        val nx = if (mirrorX) 1f - nxRaw else nxRaw
        return nx.coerceIn(0f, 1f) to ny.coerceIn(0f, 1f)
    }

    private const val EPSILON = 1e-7f
    private const val BARY_PAD = 1e-4f
}
