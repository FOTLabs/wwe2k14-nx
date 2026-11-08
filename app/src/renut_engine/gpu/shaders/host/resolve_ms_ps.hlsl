// wwe2k14 (2026-11-06): a multisampled colour resolve drawn (draw.cpp, DrawResolveMS) instead of the 2D engine's blit
// (plume deko3d's resolveTextureRegion for a region), which the copy engines' full barriers keep from overlapping the
// work around it. The destination pixel plus g_Push.translate is the source texel; its samples (g_Push.samplerIndex of
// them) are averaged, as the blit's filter and the Xenos resolve average them. present_vs draws the fullscreen
// triangle; the scissor limits it to the resolved rect.
#define UTILITY_OWN_TEXTURE_TABLE
#include "utility.hlsli"

Texture2DMS<float4> g_TexturesMS[] : register(t0, space0);

float4 main(float4 position : SV_Position) : SV_Target0
{
    const int2 texel = int2(position.xy) + int2(g_Push.translate);
    Texture2DMS<float4> source = g_TexturesMS[NonUniformResourceIndex(g_Push.textureIndex)];
    const uint samples = max(g_Push.samplerIndex, 1u);
    float4 sum = 0.0;
    for (uint i = 0; i < samples; ++i)
        sum += source.Load(texel, i);
    return sum / float(samples);
}
