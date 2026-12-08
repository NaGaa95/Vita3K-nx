#version 450

layout(location = 0) in vec2 uv_frag;
layout(binding = 0) uniform sampler2D fb;

layout(location = 0) out vec3 color_frag;

void main() {
	vec2 pixel = vec2(dFdx(uv_frag.x), dFdy(uv_frag.y));
	if (any(greaterThan(abs(pixel) * vec2(textureSize(fb, 0)), vec2(1.6)))) {
		// the frame is much larger than the screen: one read misses most of it
		vec4 offset = 0.25 * vec4(pixel, -pixel);
		color_frag = 0.25 * (textureLod(fb, uv_frag + offset.xy, 0.0).rgb + textureLod(fb, uv_frag + offset.zy, 0.0).rgb
			+ textureLod(fb, uv_frag + offset.xw, 0.0).rgb + textureLod(fb, uv_frag + offset.zw, 0.0).rgb);
	} else {
		color_frag = textureLod(fb, uv_frag, 0.0).rgb;
	}
}
