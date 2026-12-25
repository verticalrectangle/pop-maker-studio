// A triangle over the whole target; fragments locate themselves by gl_FragCoord.
#ifdef VULKAN
#define VERTEX gl_VertexIndex
#else
#define VERTEX gl_VertexID
#endif
void main() {
    vec2 p = vec2(float((VERTEX << 1) & 2), float(VERTEX & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
