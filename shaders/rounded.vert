#version 450

// Push constants (48 bytes, matches pipeline_layout_flat_):
//   vec2  pos         — top-left in screen pixels
//   vec2  size        — width × height in pixels
//   vec2  screen_size — output resolution
//   float radius      — corner radius in pixels
//   float mark        — a title button's sign, or a shadow (see rounded.frag)
//   vec4  color       — RGBA
layout(push_constant) uniform PC {
    vec2  pos;
    vec2  size;
    vec2  screen_size;
    float radius;
    float mark;
    vec4  color;
} pc;

layout(location = 0) out vec2 local_pos; // pixel coords within the quad

void main() {
    const vec2 corners[4] = vec2[](vec2(0,0), vec2(1,0), vec2(0,1), vec2(1,1));
    vec2 from = vec2(0.0), to = pc.size;
    if (pc.mark < 0.0) {
        // A shadow: the four strips around the window, not what's under it. The first
        // takes in the window's round corners.
        float reach = -pc.mark, top = min(reach + pc.radius, pc.size.y - reach);
        if (gl_InstanceIndex == 0)      to.y = top;
        else if (gl_InstanceIndex == 1) from.y = pc.size.y - reach;
        else {
            from.y = top;
            to.y = pc.size.y - reach;
            if (gl_InstanceIndex == 2) to.x = reach;
            else                       from.x = pc.size.x - reach;
        }
    }
    vec2 local  = mix(from, to, corners[gl_VertexIndex]);
    local_pos   = local;
    vec2 pixel  = pc.pos + local;
    gl_Position = vec4((pixel / pc.screen_size) * 2.0 - 1.0, 0.0, 1.0);
}
