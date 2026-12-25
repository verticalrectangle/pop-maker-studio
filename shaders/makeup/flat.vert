// Screen geometry from frame.cpp: eye and lip quads, lash ribbons.
layout(location = 0) in vec4 a_clip;
layout(location = 1) in vec4 a_data;
VARYING(0) out vec4 v_data;
void main() {
    gl_Position = a_clip;
    v_data = a_data;
}
