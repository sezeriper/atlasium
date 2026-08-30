Texture2D Texture : register(t0, space2);
SamplerState Sampler : register(s0, space2);

struct PixelInput
{
    float4 Position : SV_Position;
    float4 Color : TEXCOORD0;
    float2 UV : TEXCOORD1;
};

float4 main(PixelInput input) : SV_Target0
{
    // Both factors are premultiplied, so the product stays premultiplied.
    return input.Color * Texture.Sample(Sampler, input.UV);
}
