#version 330 core

in vec2 vTexCoord;
out vec4 FragColor;

uniform sampler2D uTexY;
uniform sampler2D uTexU;
uniform sampler2D uTexV;

// YUV -> RGB parameters (configurable color matrix and range).
// yuv = (sample[0..255] - uYuvOffset) * uYuvScale
// rgb = uYuvToRgb * yuv            (uYuvToRgb is row-major)
uniform vec3 uYuvOffset;
uniform vec3 uYuvScale;
uniform mat3 uYuvToRgb;

void main() {
    float y = texture(uTexY, vTexCoord).r * 255.0;
    float u = texture(uTexU, vTexCoord).r * 255.0;
    float v = texture(uTexV, vTexCoord).r * 255.0;

    // Offset/scale are expressed in 0..255 sample units; normalize to 0..1 here
    // so the color matrix output can be clamped to the framebuffer range.
    vec3 yuv = ((vec3(y, u, v) - uYuvOffset) * uYuvScale) / 255.0;
    vec3 rgb = uYuvToRgb * yuv;

    FragColor = vec4(clamp(rgb, 0.0, 1.0), 1.0);
}
