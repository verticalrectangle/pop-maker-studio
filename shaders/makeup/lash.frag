// One hair of a lash ribbon, as soft at its edges as the lens that took the
// photo.
VARYING(0) in vec4 v_data;              // side px, core half-width px, opacity, lightness
layout(location = 0) out vec4 o_color;
void main() {
    if (gl_FragCoord.x < f.scale.w) discard;
    float soft = f.lens.x;
    float a = (1.0 - smoothstep(v_data.y - soft, v_data.y + soft, abs(v_data.x))) * v_data.z * f.lash.w;
    o_color = vec4(to_srgb(f.lash.rgb * (1.0 + 1.5 * v_data.w) + 0.006 * v_data.w) * a, a);
}
