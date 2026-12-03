Texture2D<float4> Source : register(t0);
SamplerState LinearClamp : register(s0);

// x = sharpening 0..1, yz = one source texel, w unused. Root constants.
cbuffer BlitParams : register(b0)
{
    float4 Params;
};

struct VsOut
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

// Fullscreen triangle: no vertex buffer, no constant buffer, no root constants.
VsOut VSMain(uint id : SV_VertexID)
{
    float2 p = float2((id == 2) ? 3.0 : -1.0, (id == 1) ? 3.0 : -1.0);
    VsOut o;
    o.position = float4(p, 0.0, 1.0);
    o.uv = float2((p.x + 1.0) * 0.5, 1.0 - (p.y + 1.0) * 0.5);
    return o;
}

float4 PSMain(VsOut input) : SV_Target
{
    float4 color = Source.SampleLevel(LinearClamp, input.uv, 0);
    const float sharpen = saturate(Params.x);
    if (sharpen > 0.001)
    {
        const float2 o = Params.yz;
        float4 n = Source.SampleLevel(LinearClamp, input.uv + float2(o.x, 0), 0);
        float4 s = Source.SampleLevel(LinearClamp, input.uv - float2(o.x, 0), 0);
        float4 e = Source.SampleLevel(LinearClamp, input.uv + float2(0, o.y), 0);
        float4 w = Source.SampleLevel(LinearClamp, input.uv - float2(0, o.y), 0);
        float4 blur = (n + s + e + w) * 0.25;
        float4 lo = min(min(n, s), min(e, w));
        float4 hi = max(max(n, s), max(e, w));
        color.rgb = clamp(color.rgb + (color.rgb - blur.rgb) * sharpen,
                          lo.rgb, hi.rgb);
    }
    return color;
}
