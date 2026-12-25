// Mask-normalized separable blur, sigma = 3 taps. Texels that are not skin
// carry no weight and never bleed in. With a range, luma steps (the nose's
// edge, the jaw) hold while blotches flatten.
BLOCK(1) Pass { vec4 size; vec4 blur; } p;
TEXTURE(2) u_src;
layout(location = 0) out vec4 o_color;
void main() {
    vec2 uv = gl_FragCoord.xy * p.size.xy;
    hvec4 c0 = hvec4(textureLod(u_src, uv, p.blur.y));
    float l0 = c0.a > hfloat(1e-3) ? luma(c0.rgb / c0.a) : -1.0;
    hvec4 acc = hvec4(0.0);
    float sum = 0.0;
    for (int i = -7; i <= 7; ++i) {
        hvec4 c = hvec4(textureLod(u_src, uv + p.size.zw * float(i), p.blur.y));
        float w = exp(-float(i * i) / 18.0);
        if (p.blur.x > 0.0 && l0 >= 0.0 && c.a > hfloat(1e-3)) {
            float d = (luma(c.rgb / c.a) - l0) / (p.blur.x * (l0 + 0.02));
            w *= exp(-0.5 * d * d);
        }
        acc += c * hfloat(w);
        sum += w;
    }
    o_color = vec4(acc / hfloat(sum));             // the middle tap weighs 1
}
