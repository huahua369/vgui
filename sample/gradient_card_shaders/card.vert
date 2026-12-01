#version 450
layout(location = 0) in vec2 position_px;
layout(location = 1) in vec2 uv;
layout(location = 0) out vec2 atlas_uv;
layout(std140, set = 1, binding = 0) uniform View { vec4 scale_bias; };

void main() {
    // SDL's clip-space +Y points up; device pixels are top-left based.
    gl_Position = vec4(position_px * scale_bias.xy + scale_bias.zw, 0.0, 1.0);
    atlas_uv = uv;
}
