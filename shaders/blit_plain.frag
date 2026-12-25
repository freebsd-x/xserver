#version 450

// blit.frag where each pixel of the picture is one of the screen's and nothing is done to
// it (no opacity, contrast or round corners). As little as it can be: a CPU that draws
// has a quick way for just this.

layout(location = 0) in vec2 inTexCoord;

layout(location = 0) out vec4 outColor;

layout(binding = 1) uniform sampler2D texNearest;

void main() {
    outColor = texture(texNearest, inTexCoord);
}
