TEXTURE(2) u_src;
layout(location = 0) out vec4 o_color;
void main() { o_color = vec4(texture(u_src, gl_FragCoord.xy * f.target.zw).rgb, 1.0); }
