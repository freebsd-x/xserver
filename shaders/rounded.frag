#version 450

layout(location = 0) in  vec2 local_pos;
layout(location = 0) out vec4 out_color;

layout(push_constant) uniform PC {
    vec2  pos;
    vec2  size;
    vec2  screen_size;
    float radius;
    float mark;         // 0: the rounded rectangle; over 0, a title button's sign in its
                        // middle; under 0, the shadow of a window that far inside its edges
    vec4  color;
} pc;

// Signed distance field for a rounded rectangle centered at origin,
// half-extents `b`, corner radius `r`.  Negative inside, positive outside.
float roundedBoxSDF(vec2 p, vec2 b, float r) {
    vec2 q = abs(p) - b + r;
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

// A title button's sign, 10 across with lines 1 wide, centred at origin.
float markSDF(vec2 p, int mark) {
    if (mark == 1)                                                  // minimize: a line
        return roundedBoxSDF(p - vec2(0.0, 0.5), vec2(5.0, 0.5), 0.0);
    if (mark == 2)                                                  // maximize: a square
        return abs(roundedBoxSDF(p, vec2(4.5), 1.5)) - 0.5;
    if (mark == 3) {                                                // restore: one behind another
        float front = roundedBoxSDF(p - vec2(-1.0, 1.0), vec2(3.5), 1.5);
        float back  = roundedBoxSDF(p - vec2(1.0, -1.0), vec2(3.5), 1.5);
        return min(abs(front) - 0.5, max(abs(back) - 0.5, -front));
    }
    vec2 q = abs(p);                                                // close: a cross
    float along = clamp((q.x + q.y) * 0.5, 0.0, 4.75);
    return length(q - along) - 0.55;
}

// A window: round at its top corners only.
float windowSDF(vec2 p, vec2 b) {
    return roundedBoxSDF(p, b, p.y < 0.0 ? pc.radius : 0.0);
}

void main() {
    vec2  hsize = pc.size * 0.5;
    vec2  p     = local_pos - hsize;
    float a;
    if (pc.mark < 0.0) {
        // Dark at the window's edge and gone at the quad's, a little lower than the window.
        // None in the window: what's drawn there is already.
        const float drop = 6.0;
        vec2  window = hsize + pc.mark;
        float px     = max(fwidth(local_pos.x), 0.0001);
        float beside = clamp(windowSDF(p, window) / px + 0.5, 0.0, 1.0);
        float t      = clamp(1.0 - windowSDF(p - vec2(0.0, drop), window) / (-pc.mark - drop), 0.0, 1.0);
        a = t * t * beside;
    } else if (pc.mark > 0.5) {
        // Sharp at any display scale: the edge is one of the screen's pixels wide.
        float px = max(fwidth(local_pos.x), 0.0001);
        a = clamp(0.5 - markSDF(p, int(pc.mark + 0.5)) / px, 0.0, 1.0);
    } else {
        a = 1.0 - smoothstep(-0.5, 0.5, roundedBoxSDF(p, hsize, pc.radius));
    }
    out_color  = vec4(pc.color.rgb, pc.color.a * a);
}
