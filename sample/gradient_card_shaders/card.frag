#version 450
layout(location = 0) in vec2 atlas_uv;
layout(location = 0) out vec4 rgba;
layout(set = 2, binding = 0) uniform sampler2D atlas;
layout(std140, set = 3, binding = 0) uniform Paint {
    float origin_x, paint_width;
    uint use_atlas;
    vec4 stops[6]; // linear-light RGB, straight opaque; stop offset in .w
};

vec3 encode_srgb(vec3 linear) {
    return mix(1.055 * pow(linear, vec3(1.0 / 2.4)) - 0.055, 12.92 * linear,
               lessThanEqual(linear, vec3(0.0031308)));
}

void main() {
    float t = clamp((gl_FragCoord.x - origin_x) / paint_width, 0.0, 1.0);
    int i = 1;
    while (i < 5 && t > stops[i].w) ++i;
    vec4 a = stops[i - 1], b = stops[i];
    vec3 srgb = encode_srgb(mix(a.rgb, b.rgb, (t - a.w) / (b.w - a.w)));
    float coverage = use_atlas != 0u ? texture(atlas, atlas_uv).a : 1.0;
    rgba = vec4(srgb * coverage, coverage);
}
