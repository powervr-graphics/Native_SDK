#version 320 es

layout(set = 0, binding = 0) uniform mediump samplerCube skybox;

layout(std140, set = 0, binding = 1) uniform nnUniformBuffer
{
    highp mat4 inverseViewProjectionMatrix;
    highp mat4 projectionMatrix;
    highp mat4 viewMatrixCurrentFrame;
    highp mat4 viewMatrixPreviousFrame;
    highp vec3 cameraPosition;
    highp float exposure;
    highp int screenWidth;
    highp int screenHeight;
    mediump float emissiveIntensity;
    mediump float textureLODBias;
    highp vec2 jitter;
};

layout(location = 0) in mediump vec3 RayDir;
layout(location = 1) in highp vec4 clipPosition;
layout(location = 2) in highp vec4 clipPositionPreviousFrame;

layout(location = 0) out mediump vec4 outColor;
layout(location = 1) out highp vec2 outMotion;

void main()
{
    mediump vec3 toneMappedColor = min(texture(skybox, RayDir).rgb, 50. / exposure);
    toneMappedColor *= exposure;

    // http://filmicworlds.com/blog/filmic-tonemapping-operators/
    // Our favorite is the optimized formula by Jim Hejl and Richard Burgess-Dawson
    // We particularly like its high contrast and the fact that it is very cheap, with
    // only 4 mads and a reciprocal.
    mediump vec3 x = max(vec3(0.), toneMappedColor - vec3(0.004));
    toneMappedColor = (x * (6.2 * x + .49)) / (x * (6.175 * x + 1.7) + 0.06);

    outColor = vec4(toneMappedColor, 1.0);

    highp vec2 viewportPosition = (clipPosition.xy / clipPosition.w + 1.0f) / 2.0f;
    // If the previous frame's point was behind the camera (clip w <= 0), its screen position is
    // undefined (xy / w flips) - keep the current position, i.e. zero motion (mirrors the
    // reference plugin's ClipToPrevClip "PrevClip.w > 0" fallback).
    highp vec2 viewportPositionPreviousFrame = viewportPosition;
    if (clipPositionPreviousFrame.w > 0.0f)
    {
        viewportPositionPreviousFrame = (clipPositionPreviousFrame.xy / clipPositionPreviousFrame.w + 1.0f) / 2.0f;
    }

    outMotion = viewportPositionPreviousFrame - viewportPosition;
    outMotion.xy = vec2(outMotion.y, outMotion.x);
    outMotion *= vec2(1080, 1920);
    // The motion buffer holds absolute high-resolution (1920x1080) previous-frame pixel positions
    // (x = vertical, y = horizontal). The NSR shader samples the history at (m + parity + 0.5), so
    // for zero motion m must be the INDEX of the top-left subpixel of the 2x2 block, i.e. 2 * fx.
    // PrevHRPixel = PrevUV * HR_Extents - 1.0 with
    // PrevUV = (fx + 0.5) / 960 -> 2 * (fx + 0.5) - 1 = 2 * fx. gl_FragCoord is the pixel centre
    // (fx + 0.5), hence the -0.5.
    outMotion.xy += 2.0 * (gl_FragCoord.yx - vec2(0.5));
}
