#version 450
#extension GL_EXT_shader_explicit_arithmetic_types_int8 : require
#extension GL_EXT_shader_8bit_storage : require

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(std430, set = 0, binding = 0) readonly buffer output_buffer
{
	u8vec4 pixels[];
};

layout(rgba8, set = 0, binding = 1) uniform writeonly image2D output_image;

void main()
{
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	ivec2 output_extent = imageSize(output_image);
	if (pixel.x >= output_extent.x || pixel.y >= output_extent.y) { return; }

	u8vec4 color = pixels[pixel.y * output_extent.x + pixel.x];
	imageStore(output_image, pixel, vec4(color) / 255.0);
}
