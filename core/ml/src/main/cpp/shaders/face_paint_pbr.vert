#version 450
#pragma shader_stage(vertex)

layout(location = 0) in vec3 inPos;      // x, y in [0, 1] upright camera image space, z relative depth
layout(location = 1) in vec3 inNormal;   // smooth vertex normal in pseudo-view space
layout(location = 2) in vec3 inTangent;  // UV-aligned tangent vector for TBN normal mapping
layout(location = 3) in vec2 inUv;       // canonical MediaPipe face UV [0, 1] (top-left origin)

layout(location = 0) out vec2 vUv;
layout(location = 1) out vec3 vNormal;
layout(location = 2) out vec3 vTangent;
layout(location = 3) out vec3 vViewPos;

// Exact 128-byte push constant block (guaranteed minimum Vulkan maxPushConstantsSize).
layout(push_constant) uniform FacePbrPushConstants {
    mat4 texTransform;     // 64 B: aligns camera UV space into output viewport
    vec4 pbrParams;        // 16 B: x=metallic, y=roughness, z=sparkleStrength, w=opacity
    vec4 lightDirAndTile;  // 16 B: xyz=key light direction (view space), w=sparkle UV tiling
    uint outWidth;         // 4 B
    uint outHeight;        // 4 B
    uint flipY;            // 4 B
    uint mirrorX;          // 4 B
    vec4 ambientAndRim;    // 16 B: rgb=ambient/rim tint, w=rimIntensity
} pc;

void main() {
    vec2 imgUv = inPos.xy;
    if (pc.mirrorX != 0u) {
        imgUv.x = 1.0 - imgUv.x;
    }
    if (pc.flipY != 0u) {
        imgUv.y = 1.0 - imgUv.y;
    }

    // Apply SurfaceOutput inverse/display alignment (stored as linear 2D affine in texTransform).
    vec2 outUv = (pc.texTransform * vec4(imgUv, 0.0, 1.0)).xy;
    vec2 ndc = outUv * 2.0 - 1.0;

    // Map relative depth into Vulkan [0, 1] clip depth safely (without depth clipping near nose).
    float clipZ = clamp(0.5 + inPos.z * 0.5, 0.05, 0.95);
    gl_Position = vec4(ndc, clipZ, 1.0);

    vUv = inUv;
    vNormal = normalize(inNormal);
    vTangent = normalize(inTangent);
    vViewPos = vec3(ndc.x, -ndc.y, -inPos.z);
}
