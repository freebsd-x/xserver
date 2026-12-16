#version 450

layout(location = 0) in vec2 inTexCoord;
layout(location = 1) in float inOpacity;
layout(location = 2) flat in float inEffects;

layout(location = 0) out vec4 outColor;

layout(binding = 0) uniform sampler2D texSampler;

layout(binding = 1) uniform sampler2D texNearest;   // the same, not filtered

// Each pixel of the picture is one of the screen: taken as it is. Drawn by a CPU,
// filtering it only to get the same takes twice as long.
layout(constant_id = 0) const bool kExact = false;

void main() {
    vec4 texColor = kExact ? texture(texNearest, inTexCoord) : texture(texSampler, inTexCoord);

    // Drawn much smaller than it is (a window's small picture): the average of what each
    // pixel covers. One look in the middle of it missed thin things, letters above all.
    vec2 dx = dFdx(inTexCoord), dy = dFdy(inTexCoord);
    vec2 covers = (abs(dx) + abs(dy)) * vec2(textureSize(texSampler, 0));
    float most = max(covers.x, covers.y);
    if (most > 1.5) {
        int n = int(clamp(ceil(most * 0.5), 2.0, 6.0));   // (each look is at 2 x 2 pixels)
        vec4 sum = vec4(0.0);
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                vec2 at = (vec2(x, y) + 0.5) / float(n) - 0.5;
                sum += textureLod(texSampler, inTexCoord + at.x * dx + at.y * dy, 0.0);
            }
        texColor = sum / float(n * n);
    }

    // Output RGB directly. Vulkan format (B8G8R8A8) and DRM format (XRGB8888)
    // will natively align the bytes correctly for the physical display.
    // Multiply the surface's own per-pixel alpha by the window opacity so a
    // surface that is partly transparent (e.g. the desktop shell, whose empty
    // desktop area is cleared to alpha 0 to let app windows below it show
    // through) blends correctly. Opaque apps have texColor.a == 1, so this is
    // unchanged for them.
    vec3 rgb = texColor.rgb;
    float radius = floor(inEffects * 0.5);
    if (inEffects - 2.0 * radius > 0.5) {
        // High contrast (an accessibility setting): brightness pushed apart so
        // dark backgrounds go black and light text white, hue kept. Dim text
        // on a dark panel (0.5 on 0.12) becomes near-white on black.
        float l = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
        float t = clamp((l - 0.12) * 2.2, 0.0, 1.0);
        rgb = l > 0.001 ? clamp(rgb * (t / l), 0.0, 1.0) : vec3(0.0);
    }
    float shown = 1.0;
    if (radius > 0.0) {
        // Its two top corners cut round, in pixels of the screen.
        vec2 size = 1.0 / max(fwidth(inTexCoord), vec2(1e-6));
        vec2 p = inTexCoord * size;
        vec2 in_corner = vec2(radius) - vec2(min(p.x, size.x - p.x), p.y);
        if (in_corner.x > 0.0 && in_corner.y > 0.0)
            shown = clamp(radius - length(in_corner) + 0.5, 0.0, 1.0);
    }
    outColor = vec4(rgb, texColor.a * inOpacity * shown);
}
