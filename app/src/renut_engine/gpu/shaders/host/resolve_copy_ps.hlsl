// banjo-nx (2026-10-18): a colour resolve drawn instead of copied (draw.cpp, DrawResolveCopy). deko3d copies images on
// the copy engine, which needs the whole GPU idle before and after it; a draw is ordered like any other. The destination
// pixel plus g_Push.translate is the source texel, read with Load through a view of the surface's own format (the
// destination has the same format, so every texel is written back with its bits). present_vs draws the fullscreen
// triangle; the scissor limits it to the resolved rect.
#include "utility.hlsli"

// wwe2k14 (2026-11-13, wwe2k14_heavy_scene_scale): g_Push.param0 > 0 is a stretched copy of a scene drawn into the
// top-left part of its target: the source point is the destination pixel times g_Push.scale plus g_Push.translate,
// clamped to the drawn part ([0.5, (param0, param1)], texel units, so a bilinear tap never reaches past it), read
// bilinear through g_Push.samplerIndex. param0 0 (every other caller: UtilityPush{}) is the exact copy below.
float4 main(float4 position : SV_Position) : SV_Target0
{
    if (g_Push.param0 > 0.0)
    {
        uint width, height;
        g_Textures[NonUniformResourceIndex(g_Push.textureIndex)].GetDimensions(width, height);
        const float2 p = clamp(position.xy * g_Push.scale + g_Push.translate, float2(0.5, 0.5),
                               float2(g_Push.param0, g_Push.param1));
        return g_Textures[NonUniformResourceIndex(g_Push.textureIndex)].SampleLevel(
            g_Samplers[NonUniformResourceIndex(g_Push.samplerIndex)], p / float2(width, height), 0.0);
    }
    const int2 texel = int2(position.xy) + int2(g_Push.translate);
    return g_Textures[NonUniformResourceIndex(g_Push.textureIndex)].Load(int3(texel, 0));
}
