package com.example.detectionexample.facemesh

import com.example.detectionexample.models.FaceMeshFrame
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class FaceMeshRaycasterTest {

    private fun buildCanonicalFlatFaceMesh(): FaceMeshFrame {
        val xyz = FloatArray(FaceMeshFrame.LANDMARK_COUNT * 3)
        // Map each landmark cleanly from its canonical UV into [0.2, 0.8] upright camera space
        // with a gentle nose bump (smaller z = closer to camera) to verify closest-triangle depth test.
        for (vi in 0 until FaceMeshTopology.VERTEX_COUNT) {
            val lmIdx = FaceMeshTopology.landmarkIndex[vi]
            val u = FaceMeshTopology.uvs[vi * 2]
            val v = FaceMeshTopology.uvs[vi * 2 + 1]
            xyz[lmIdx * 3 + 0] = 0.2f + u * 0.6f
            xyz[lmIdx * 3 + 1] = 0.2f + v * 0.6f
            val dx = u - 0.5f
            val dy = v - 0.5f
            xyz[lmIdx * 3 + 2] = -0.15f + (dx * dx + dy * dy) * 0.3f
        }
        return FaceMeshFrame(
            landmarks468 = xyz,
            imageWidth = 640,
            imageHeight = 480,
            timestampNs = 1L,
        )
    }

    @Test
    fun `canonical MediaPipe topology invariants hold`() {
        assertEquals(468, FaceMeshTopology.LANDMARK_COUNT)
        assertEquals(468, FaceMeshTopology.VERTEX_COUNT)
        assertEquals(898, FaceMeshTopology.TRIANGLE_COUNT)
        assertEquals(898 * 3, FaceMeshTopology.INDEX_COUNT)
        assertEquals(FaceMeshTopology.VERTEX_COUNT * 2, FaceMeshTopology.uvs.size)

        for (lm in FaceMeshTopology.landmarkIndex) {
            assertTrue(lm in 0 until FaceMeshTopology.LANDMARK_COUNT)
        }
        for (idx in FaceMeshTopology.indices) {
            assertTrue(idx in 0 until FaceMeshTopology.VERTEX_COUNT)
        }
        for (coord in FaceMeshTopology.uvs) {
            assertTrue("UV out of [0,1]: $coord", coord in 0f..1f)
        }
    }

    @Test
    fun `normalizedToUv and uvToNormalized round-trip inside face mask`() {
        val mesh = buildCanonicalFlatFaceMesh()
        val u0 = 0.5f
        val v0 = 0.5f
        val projected = FaceMeshRaycaster.uvToNormalized(mesh, u0, v0)
        assertNotNull(projected)
        val (nx, ny) = projected!!
        assertEquals(0.5f, nx, 0.01f)
        assertEquals(0.5f, ny, 0.01f)

        val hit = FaceMeshRaycaster.normalizedToUv(mesh, nx, ny)
        assertNotNull(hit)
        assertEquals(u0, hit!!.u, 0.01f)
        assertEquals(v0, hit.v, 0.01f)

        // Outside the face bounding box returns null
        assertNull(FaceMeshRaycaster.normalizedToUv(mesh, 0.01f, 0.01f))
    }

    @Test
    fun `viewPixelToNormalized handles FILL_CENTER crop and front-camera mirroring`() {
        // 1280x720 image (16:9) inside 1000x1000 square view -> crops 21.875% off left & right
        val (nxLeft, nyTop) = FaceMeshRaycaster.viewPixelToNormalized(
            sx = 0f, sy = 0f,
            viewWidth = 1000f, viewHeight = 1000f,
            imageWidth = 1280f, imageHeight = 720f,
            mirrorX = false,
        )
        assertEquals(0.21875f, nxLeft, 0.001f)
        assertEquals(0f, nyTop, 0.001f)

        val (nxCenter, nyCenter) = FaceMeshRaycaster.viewPixelToNormalized(
            sx = 500f, sy = 500f,
            viewWidth = 1000f, viewHeight = 1000f,
            imageWidth = 1280f, imageHeight = 720f,
            mirrorX = true,
        )
        assertEquals(0.5f, nxCenter, 0.001f)
        assertEquals(0.5f, nyCenter, 0.001f)
    }
}
