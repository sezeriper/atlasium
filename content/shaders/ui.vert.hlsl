struct VertexInput
{
    float2 Position : TEXCOORD0;
    float4 Color : TEXCOORD1;
    float2 UV : TEXCOORD2;
};

struct VertexOutput
{
    float4 Position : SV_Position;
    float4 Color : TEXCOORD0;
    float2 UV : TEXCOORD1;
};

cbuffer UniformBlock : register(b0, space1)
{
    float4x4 Transform : packoffset(c0);
    float4 Translation : packoffset(c4);
};

VertexOutput main(VertexInput input)
{
    VertexOutput output;
    // z = 0.5 keeps NDC z inside SDL GPU's portable [0, 1] range (no depth target).
    output.Position = mul(Transform, float4(input.Position + Translation.xy, 0.5, 1.0));
    output.Color = input.Color;
    output.UV = input.UV;
    return output;
}
