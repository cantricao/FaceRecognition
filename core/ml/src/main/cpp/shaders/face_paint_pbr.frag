#version 450
#pragma shader_stage(fragment)

layout(location = 0) in vec2 vUv;
layout(location = 1) in vec3 vNormal;
layout(location = 2) in vec3 vTangent;
layout(location = 3) in vec3 vViewPos;

layout(location = 0) out vec4 outColor;

// Binding 0: offscreen Jetpack Ink 512x512 RGBA8 UV canvas (updated only when strokes change)
layout(binding = 0) uniform sampler2D uPaintAlbedo;
// Binding 1: seamless 256x256 tangent-space sparkle normal map (analogous to Apple sparkly.png)
layout(binding = 1) uniform sampler2D uSparkleNormal;

layout(push_constant) uniform FacePbrPushConstants {
    mat4 texTransform;     // 64 B
    vec4 pbrParams;        // 16 B: x=metallic, y=roughness, z=sparkleStrength, w=opacity
    vec4 lightDirAndTile;  // 16 B: xyz=key light dir, w=sparkle UV scale
    uint outWidth;         // 4 B
    uint outHeight;        // 4 B
    uint flipY;            // 4 B
    uint mirrorX;          // 4 B
    vec4 ambientAndRim;    // 16 B: rgb=ambient/rim tint, w=rimIntensity
} pc;

const float PI = 3.14159265359;

float distributionGGX(vec3 N, vec3 H, float roughness) {
    float a = roughness * roughness;
    float a2 = a * a;
    float NdotH = max(dot(N, H), 0.0);
    float NdotH2 = NdotH * NdotH;
    float denom = (NdotH2 * (a2 - 1.0) + 1.0);
    denom = PI * denom * denom;
    return a2 / max(denom, 1e-5);
}

float geometrySchlickGGX(float NdotV, float roughness) {
    float r = roughness + 1.0;
    float k = (r * r) / 8.0;
    return NdotV / max(NdotV * (1.0 - k) + k, 1e-5);
}

float geometrySmith(vec3 N, vec3 V, vec3 L, float roughness) {
    return geometrySchlickGGX(max(dot(N, V), 0.0), roughness) *
           geometrySchlickGGX(max(dot(N, L), 0.0), roughness);
}

vec3 fresnelSchlick(float cosTheta, vec3 F0) {
    return F0 + (1.0 - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

vec3 acesFilm(vec3 x) {
    return clamp((x * (2.51 * x + 0.03)) / (x * (2.43 * x + 0.59) + 0.14), 0.0, 1.0);
}

void main() {
    vec4 albedoSample = texture(uPaintAlbedo, vUv);
    if (albedoSample.a < 0.04) {
        discard;
    }

    vec3 baseColor = albedoSample.rgb;
    float metallic = clamp(pc.pbrParams.x, 0.0, 1.0);
    float roughness = clamp(pc.pbrParams.y, 0.06, 1.0);
    float sparkleStrength = clamp(pc.pbrParams.z, 0.0, 2.0);
    float alpha = clamp(albedoSample.a * pc.pbrParams.w, 0.0, 1.0);

    // Orthonormal TBN frame for tangent-space glitter normal perturbation.
    vec3 N0 = normalize(vNormal);
    vec3 T = vTangent - N0 * dot(N0, vTangent);
    float tLen = length(T);
    T = (tLen > 1e-4) ? (T / tLen) : vec3(1.0, 0.0, 0.0);
    vec3 B = cross(N0, T);

    float tileScale = max(pc.lightDirAndTile.w, 1.0);
    vec3 mapN = texture(uSparkleNormal, vUv * tileScale).xyz * 2.0 - 1.0;
    mapN.xy *= sparkleStrength;
    vec3 N = normalize(T * mapN.x + B * mapN.y + N0 * max(mapN.z, 0.15));

    vec3 V = normalize(vec3(0.0, 0.0, 1.0) - vViewPos * 0.18);
    vec3 Lkey = normalize(pc.lightDirAndTile.xyz);
    vec3 Lfill = normalize(vec3(-0.55, -0.25, 0.80));

    vec3 F0 = mix(vec3(0.04), baseColor, metallic);

    // Key light (Cook-Torrance GGX)
    vec3 Hk = normalize(V + Lkey);
    float NdotLk = max(dot(N, Lkey), 0.0);
    float NdotV = max(dot(N, V), 0.0);
    float Dk = distributionGGX(N, Hk, roughness);
    float Gk = geometrySmith(N, V, Lkey, roughness);
    vec3 Fk = fresnelSchlick(max(dot(Hk, V), 0.0), F0);
    vec3 specK = (Dk * Gk * Fk) / max(4.0 * NdotV * NdotLk, 1e-4);
    vec3 kDk = (vec3(1.0) - Fk) * (1.0 - metallic);
    vec3 lo = (kDk * baseColor / PI + specK) * vec3(2.35, 2.28, 2.15) * NdotLk;

    // Soft fill light (broad metallic sheen)
    vec3 Hf = normalize(V + Lfill);
    float NdotLf = max(dot(N, Lfill), 0.0);
    float Df = distributionGGX(N, Hf, min(1.0, roughness + 0.18));
    vec3 Ff = fresnelSchlick(max(dot(Hf, V), 0.0), F0);
    vec3 specF = Df * Ff * 0.35;
    lo += ((vec3(1.0) - Ff) * (1.0 - metallic) * baseColor / PI + specF) *
          vec3(0.85, 0.92, 1.05) * NdotLf;

    // High-frequency sparkle glint highlight modulated by flake tilt
    float flakeTilt = length(mapN.xy);
    float glint = pow(max(dot(N, Hk), 0.0), mix(18.0, 96.0, 1.0 - roughness));
    vec3 sparkleGlint = mix(vec3(1.0), baseColor, metallic * 0.65) * glint * flakeTilt * sparkleStrength * 1.4;

    // Grazing Fresnel rim + subtle ambient bounce
    float rim = pow(1.0 - NdotV, 3.0) * pc.ambientAndRim.w;
    vec3 ambient = baseColor * (0.28 + 0.12 * (1.0 - metallic)) +
                   mix(pc.ambientAndRim.rgb, baseColor, metallic * 0.5) * rim;

    vec3 color = ambient + lo + sparkleGlint;
    color = mix(color, acesFilm(color), 0.65);
    outColor = vec4(clamp(color, 0.0, 1.0), alpha);
}
