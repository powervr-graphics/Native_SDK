#version 450

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform sampler2D color_image;
layout(set = 0, binding = 1) uniform sampler2D motion_image;
layout(set = 0, binding = 2) uniform sampler2D depth_image;
layout(rgba8, set = 0, binding = 3) uniform writeonly image2D packed_input_image;

layout(std430, set = 0, binding = 4) writeonly buffer motion_vectors
{
	float motion[2][IM_H][IM_W];
};

void main()
{
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	if (pixel.x >= IM_W || pixel.y >= IM_H) { return; }

	vec4 color = texelFetch(color_image, pixel, 0);
	vec2 motionVector = texelFetch(motion_image, pixel, 0).rg;
	float depth = texelFetch(depth_image, pixel, 0).r;

	motion[0][pixel.y][pixel.x] = motionVector.r;
	motion[1][pixel.y][pixel.x] = motionVector.g;

	//! The NSR shader decodes all 4 channels with (value * 2.0 - 1.0).
	//! The depth binding must be a DEPTH-aspect-only view: a combined depth+stencil view is not a legal
	//! sampled image and reads back 0.0 (see VulkanNeuralSuperResolution.cpp, offscreenDepthSampledImageView).
	imageStore(packed_input_image, pixel, vec4(color.rgb, 1.0 - depth));
}
