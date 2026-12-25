// ARKit's face mesh in the frame's own camera.
layout(location = 0) in vec3 a_pos;     // anchor space, m
layout(location = 1) in vec3 a_nrm;
layout(location = 2) in vec2 a_uv;
layout(location = 3) in vec3 a_canon;   // the same point on the canonical head, mm
VARYING(0) out vec2 v_uv;
VARYING(1) out vec3 v_view;
VARYING(2) out vec3 v_nrm;
VARYING(3) out vec3 v_canon;
void main() {
    gl_Position = f.mvp * vec4(a_pos, 1.0);
    v_uv = a_uv;
    v_view = (f.mv * vec4(a_pos, 1.0)).xyz;
    v_nrm = (f.mv * vec4(a_nrm, 0.0)).xyz;
    v_canon = a_canon;
}
