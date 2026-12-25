// The wearer's own skin color: cheeks, nose and chin, where hair rarely falls.
// Premultiplied; the 1×1 mip is the mean.
BLOCK(1) Pass { vec4 size; vec4 blur; } p;
TEXTURE(2) u_src;
VARYING(0) in vec2 v_uv;
VARYING(1) in vec3 v_view;
VARYING(2) in vec3 v_nrm;
VARYING(3) in vec3 v_canon;
layout(location = 0) out vec4 o_skin;
void main() {
    float x = abs(v_canon.x), y = v_canon.y;
    float w = (1.0 - smoothstep(44.0, 54.0, x)) * (1.0 - smoothstep(8.0, 14.0, y)) * smoothstep(-72.0, -62.0, y);
    w *= 1.0 - (1.0 - smoothstep(26.0, 32.0, x)) * smoothstep(-52.0, -47.0, y) * (1.0 - smoothstep(-28.0, -23.0, y));
    w *= smoothstep(0.3, 0.6, dot(normalize(v_nrm), normalize(-v_view)));
    o_skin = vec4(to_lin(texture(u_src, gl_FragCoord.xy * p.size.xy).rgb) * w, w);
}
