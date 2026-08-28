struct PixelInput
{
    float4 Position : SV_Position;
    float3 Normal : TEXCOORD0;
    float3 Color : TEXCOORD1;
    float2 UV : TEXCOORD2;
};

float4 main(PixelInput input) : SV_Target0
{
    return float4(1.0, 0.0, 0.0, 0.2);
}
